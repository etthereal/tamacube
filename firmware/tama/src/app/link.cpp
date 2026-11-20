#include "link.h"

#include <WiFi.h>
#include <esp_heap_caps.h>
#include <esp_now.h>
#include <esp_wifi.h>

#include "app.h"
#include "core_exports.h"

constexpr int RX_QUEUE = 1024;  // records, in PSRAM
constexpr int TX_QUEUE = 1024;
constexpr int RECORDS_PER_FRAME = 14;
constexpr int RECORD_SIZE = 16;
constexpr uint8_t FRAME_RECORDS = 0xA7;  // {A7, seq, records...}
constexpr uint8_t BEACON_0 = 0x7A, BEACON_1 = 0x71;
constexpr uint32_t BEACON_INTERVAL_MS = 50;
constexpr uint32_t PEER_QUIET_MS = 8000;    // no frame or beacon for this long: the other board is gone
constexpr uint32_t FRAME_TIMEOUT_MS = 100;  // no send callback for this long: send the frame again
constexpr int FAILED_FRAMES_BEFORE_FORGET = 8;
constexpr int SEND_ERRORS_BEFORE_RESTART = 25;
constexpr uint32_t REPORT_INTERVAL_MS = 5000;
constexpr uint8_t FIRST_CHANNEL = 1, LAST_CHANNEL = 13;

static const uint8_t BROADCAST[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

static LinkMode mode = LINK_ESPNOW;
static bool radioUp = false;
static bool radioRestartDue = false;  // sends kept failing: linkRadioTick turns the radio off, outside the game's turn
static uint8_t channel = FIRST_CHANNEL;

// ---- receive side: records from the other board, read by the game --------------------------------------------------------
static uint8_t (*rxRing)[RECORD_SIZE];
static volatile uint32_t rxWrite = 0, rxRead = 0, rxDropped = 0;
static portMUX_TYPE rxLock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t recordsIn = 0, recordsOut = 0;
static int lastFrameSeq = -1;

static void pushReceived(const uint8_t *record) {
  portENTER_CRITICAL(&rxLock);
  if (rxRing && rxWrite - rxRead < RX_QUEUE) {
    memcpy(rxRing[rxWrite % RX_QUEUE], record, RECORD_SIZE);
    rxWrite++;
  } else {
    rxDropped++;
  }
  portEXIT_CRITICAL(&rxLock);
  recordsIn++;
}

void linkAcceptBridgeRecord(const uint8_t *record) {
  pushReceived(record);
}

// ---- the other board ----------------------------------------------------------------------------------------------------------
static uint8_t peerMac[6];
static volatile bool peerSeen = false;
static bool peerAdded = false;
static volatile uint32_t peerHeardMs = 0;
static volatile uint8_t beaconChannel = 0, beaconFixed = 0;
static uint8_t beaconMac[6];
static uint32_t beaconSentMs = 0, reportMs = 0;

static volatile uint32_t sendOk = 0, sendFail = 0, beaconsIn = 0, failedFrameRun = 0;
static uint32_t sendErrors = 0, sendErrorRun = 0;
static int lastSendError = 0;

// ---- send side: a queue of records, sent as frames with one frame in flight ---------------------------------------------
static uint8_t (*txRing)[RECORD_SIZE];
static uint32_t txWrite = 0, txRead = 0, txDropped = 0;
enum FrameState : uint8_t { FRAME_IDLE, FRAME_IN_FLIGHT, FRAME_DELIVERED, FRAME_FAILED };
static volatile uint8_t frameState = FRAME_IDLE;
static uint8_t frameSeq = 0, frameRecords = 0;
static uint32_t frameSentMs = 0, framesResent = 0;

static void onReceive(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  if (len == 4 && data[0] == BEACON_0 && data[1] == BEACON_1) {
    if (info && info->src_addr)
      memcpy(beaconMac, info->src_addr, 6);
    beaconChannel = data[2];
    beaconFixed = data[3];
    beaconsIn++;
    peerHeardMs = millis();
    return;
  }
  peerHeardMs = millis();
  if (len >= 2 && data[0] == FRAME_RECORDS && (len - 2) % RECORD_SIZE == 0) {
    if (data[1] == lastFrameSeq)
      return;  // a repeat: the frame arrived but its acknowledgement was lost
    lastFrameSeq = data[1];
    for (int o = 2; o + RECORD_SIZE <= len; o += RECORD_SIZE)
      pushReceived(data + o);
    return;
  }
  for (int o = 0; o + RECORD_SIZE <= len; o += RECORD_SIZE)
    pushReceived(data + o);  // plain records (USB bridge tests)
}

static void onSent(const esp_now_send_info_t *tx, esp_now_send_status_t status) {
  if (!tx || !tx->des_addr || tx->des_addr[0] == 0xFF)
    return;  // beacons and broadcasts have no acknowledgement
  if (status == ESP_NOW_SEND_SUCCESS) {
    sendOk++;
    failedFrameRun = 0;
  } else {
    sendFail++;
    failedFrameRun++;
  }
  if (frameState == FRAME_IN_FLIGHT)
    frameState = status == ESP_NOW_SEND_SUCCESS ? FRAME_DELIVERED : FRAME_FAILED;
}

static void forgetPeerAndQueue() {
  txRead = txWrite;
  frameRecords = 0;
  frameState = FRAME_IDLE;
  lastFrameSeq = -1;
}

// Moves the send queue along; called often from the main task.
static void pumpSendQueue() {
  const uint32_t ms = millis();
  if (failedFrameRun >= FAILED_FRAMES_BEFORE_FORGET && peerAdded) {
    // Frames to the peer are not acknowledged (it left, or we are on different channels). Hammering it fills ESP-NOW's queue
    // (error NO_MEM, nothing sent for minutes): forget it and find it again from its beacons.
    failedFrameRun = 0;
    esp_now_del_peer(peerMac);
    peerAdded = false;
    peerSeen = false;
    frameState = FRAME_IDLE;
    Serial.println("[link] peer not acking - searching for it again");
  }
  if (frameState == FRAME_DELIVERED) {
    txRead += frameRecords;
    frameRecords = 0;
    frameSeq++;
    frameState = FRAME_IDLE;
  } else if (frameState == FRAME_FAILED) {
    frameState = FRAME_IDLE;
    framesResent++;  // the same frame goes out again
  } else if (frameState == FRAME_IN_FLIGHT && ms - frameSentMs > FRAME_TIMEOUT_MS) {
    frameState = FRAME_IDLE;
    framesResent++;  // no callback: try again
  }
  if (frameState != FRAME_IDLE || txWrite == txRead)
    return;

  if (!frameRecords)
    frameRecords = (uint8_t)min<uint32_t>(txWrite - txRead, RECORDS_PER_FRAME);
  uint8_t frame[2 + RECORD_SIZE * RECORDS_PER_FRAME];
  frame[0] = FRAME_RECORDS;
  frame[1] = frameSeq;
  for (int k = 0; k < frameRecords; k++)
    memcpy(frame + 2 + RECORD_SIZE * k, txRing[(txRead + k) % TX_QUEUE], RECORD_SIZE);
  const bool unicast = peerAdded;
  frameState = FRAME_IN_FLIGHT;
  frameSentMs = ms;
  const esp_err_t err = esp_now_send(unicast ? peerMac : BROADCAST, frame, 2 + RECORD_SIZE * frameRecords);
  if (err != ESP_OK) {  // queue busy or peer gone: try again next call. A long run of these means the peer entry is bad
    frameState = FRAME_IDLE;
    lastSendError = err;
    sendErrors++;
    if (++sendErrorRun >= SEND_ERRORS_BEFORE_RESTART) {
      sendErrorRun = 0;
      Serial.printf("[link] send keeps failing (err 0x%x, internal heap free %u): restarting the radio\n",
                    (unsigned)err, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
      radioRestartDue = true;  // not here: this can be inside the core's link_tx, which goes on using E->link
    }
    return;
  }
  sendErrorRun = 0;
  if (!unicast)
    frameState = FRAME_DELIVERED;  // broadcast (no peer yet): nothing acknowledges it
}

static void sendBeacon() {
  const uint8_t beacon[4] = {BEACON_0, BEACON_1, channel, 0};
  esp_now_send(BROADCAST, beacon, sizeof beacon);
}

static void followBeacon() {
  const uint8_t heard = beaconChannel;
  if (!heard)
    return;
  beaconChannel = 0;
  if (beaconFixed && heard != channel && heard >= FIRST_CHANNEL && heard <= LAST_CHANNEL) {
    channel = heard;  // the other board cannot move: go to its channel
    esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
    Serial.printf("[link] moved to the other board's channel %u\n", channel);
  }
  if (!peerSeen && (heard == channel || !beaconFixed)) {
    memcpy(peerMac, beaconMac, 6);
    peerSeen = true;
  }
}

static void addPeerIfNeeded() {
  if (!peerSeen || peerAdded)
    return;
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, peerMac, 6);
  peer.channel = 0;
  peer.encrypt = false;
  peerAdded = esp_now_add_peer(&peer) == ESP_OK || esp_now_is_peer_exist(peerMac);
  Serial.printf("[link] other board %02x:%02x:%02x:%02x:%02x:%02x on channel %u%s\n", peerMac[0], peerMac[1],
                peerMac[2], peerMac[3], peerMac[4], peerMac[5], channel,
                peerAdded ? "" : " (add failed, staying on broadcast)");
}

static void dropQuietPeer() {
  // Signed, and the clock read after peerHeardMs: a beacon arriving during this tick (receive callback, other core) stamps a time
  // later than one read at the top of the tick, and the unsigned difference wrapped to ~49 days: the peer was dropped with the
  // records queued for it, every few seconds, cutting IR messages short (2026-11-20).
  const uint32_t heard = peerHeardMs;
  if (!peerSeen || (int32_t)(millis() - heard) <= (int32_t)PEER_QUIET_MS)
    return;
  if (peerAdded)
    esp_now_del_peer(peerMac);
  peerSeen = false;
  peerAdded = false;
  forgetPeerAndQueue();  // what was queued for it is dropped
  Serial.println("[link] other board quiet - back to searching");
}

static void reportHealth(uint32_t ms) {
  if (!peerSeen || ms - reportMs < REPORT_INTERVAL_MS)
    return;
  reportMs = ms;
  Serial.printf(
      "[link] ch %u  records out %lu in %lu (dropped %lu)  frames ok %lu failed %lu resent %lu  queued %lu lost %lu  "
      "beacons in %lu  ir tx %lu rx %lu  send errors %lu (last 0x%x)  heap %u\n",
      channel, (unsigned long)recordsOut, (unsigned long)recordsIn, (unsigned long)rxDropped, (unsigned long)sendOk,
      (unsigned long)sendFail, (unsigned long)framesResent, (unsigned long)(txWrite - txRead), (unsigned long)txDropped,
      (unsigned long)beaconsIn, (unsigned long)E->irg_tx_events, (unsigned long)E->irg_rx_events,
      (unsigned long)sendErrors, (unsigned)lastSendError, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
}

void linkRadioTick() {
  if (!radioUp || mode != LINK_ESPNOW)
    return;
  if (radioRestartDue) {
    radioRestartDue = false;
    linkRadioStop();  // the game's link code starts it again when it next uses the IR port
    return;
  }
  pumpSendQueue();
  const uint32_t ms = millis();
  if (ms - beaconSentMs >= BEACON_INTERVAL_MS) {
    beaconSentMs = ms;
    sendBeacon();
  }
  followBeacon();
  addPeerIfNeeded();
  dropQuietPeer();
  reportHealth(ms);
}

void linkRadioStop() {
  if (!radioUp || mode != LINK_ESPNOW)
    return;
  esp_now_unregister_recv_cb();
  esp_now_unregister_send_cb();
  esp_now_deinit();
  WiFi.mode(WIFI_OFF);
  radioUp = false;
  peerSeen = false;
  peerAdded = false;
  beaconChannel = 0;
  forgetPeerAndQueue();
  rxRead = rxWrite;
  link_close(&E->auto_link_storage);
  E->link = NULL;
  Serial.println("[link] radio off (not on the Link screen)");
}

bool linkRadioUp() {
  return radioUp;
}
bool linkTrafficPending() {
  return txWrite != txRead || rxRead != rxWrite;
}
void linkSetMode(LinkMode m) {
  mode = m;
}
LinkMode linkMode() {
  return mode;
}

LinkCounters linkCounters() {
  return {recordsOut, recordsIn, rxDropped,  sendOk,        sendFail, framesResent, txWrite - txRead,
          txDropped,  beaconsIn, sendErrors, lastSendError, channel,  radioUp};
}

// ---- the core's transport interface (core/link_esp.c) ------------------------------------------------------------------------

extern "C" int linkxport_start(void) {
  if (radioUp)
    return 1;
  if (!rxRing)
    rxRing = (uint8_t (*)[RECORD_SIZE])heap_caps_calloc(RX_QUEUE, RECORD_SIZE, MALLOC_CAP_SPIRAM);
  if (!txRing)
    txRing = (uint8_t (*)[RECORD_SIZE])heap_caps_calloc(TX_QUEUE, RECORD_SIZE, MALLOC_CAP_SPIRAM);
  if (mode == LINK_ESPNOW) {
    const unsigned freeBefore = heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                   largestBefore = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    const bool started = WiFi.mode(WIFI_STA);
    wifi_mode_t wifiMode = WIFI_MODE_NULL;
    esp_wifi_get_mode(&wifiMode);
    Serial.printf("[link] Wi-Fi %s (mode %d), internal heap %u free / %u largest before, %u after\n",
                  started ? "started" : "FAILED to start", (int)wifiMode, freeBefore, largestBefore,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    esp_wifi_set_channel(FIRST_CHANNEL, WIFI_SECOND_CHAN_NONE);
    channel = FIRST_CHANNEL;
    if (esp_now_init() != ESP_OK) {
      Serial.println("[link] ESP-NOW init failed");
      return 0;
    }
    esp_now_register_recv_cb(onReceive);
    esp_now_register_send_cb(onSent);
    esp_now_peer_info_t broadcast = {};
    memcpy(broadcast.peer_addr, BROADCAST, 6);
    broadcast.channel = 0;  // 0 = the current channel
    broadcast.encrypt = false;
    esp_now_add_peer(&broadcast);
    Serial.printf("[link] ESP-NOW up (searching from channel %u)\n", channel);
  } else {
    Serial.println("[link] USB serial bridge mode");
  }
  radioUp = true;
  return 1;
}

extern "C" void linkxport_send(const uint8_t *record) {
  recordsOut++;
  if (mode == LINK_ESPNOW) {
    if (!txRing)
      return;
    if (txWrite - txRead >=
        TX_QUEUE - RECORDS_PER_FRAME) {  // the peer has been gone for long: do not grow without bound
      txDropped++;
      return;
    }
    memcpy(txRing[txWrite % TX_QUEUE], record, RECORD_SIZE);
    txWrite++;
    pumpSendQueue();
  } else {
    uint8_t frame[2 + RECORD_SIZE] = {0xA5, 0x5A};
    memcpy(frame + 2, record, RECORD_SIZE);
    Serial.write(frame, sizeof frame);
  }
}

extern "C" int linkxport_avail(void) {
  return rxRead != rxWrite;
}

extern "C" int linkxport_recv(uint8_t *record) {
  int got = 0;
  portENTER_CRITICAL(&rxLock);
  if (rxRead != rxWrite) {
    memcpy(record, rxRing[rxRead % RX_QUEUE], RECORD_SIZE);
    rxRead++;
    got = 1;
  }
  portEXIT_CRITICAL(&rxLock);
  return got;
}
