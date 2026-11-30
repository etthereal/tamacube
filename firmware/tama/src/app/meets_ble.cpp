#include "../flavor.h"
#if TAMA_HAS_MEETS_BLUETOOTH   /* the whole file: see flavor.h */
#include "meets_ble.h"

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <host/ble_gatt.h>
#include <host/ble_hs.h>
#include <functional>
#include <map>
#include <string>
#include <vector>
// The library makes ~BLEService private and never deletes a service itself (only one the server removed), so each radio start left
// one behind with its four FreeRTOS semaphores: 356 bytes of internal memory in the middle of the free space, which split the largest
// free piece a little more every visit + sleep (board, 2026-11-21/22). Opened up here only so radioDown() can delete it: the class is
// unchanged (GCC lays out members the same whatever their access), the system headers above are already in.
#define private public
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEService.h>
#undef private
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <sdkconfig.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <host/ble_hs.h>

#include "../meets/meets_core.h"
#include "../meets/meets_module.h"

namespace {

constexpr uint16_t SERVICE_UUID = 0xFFF0, NOTIFY_UUID = 0xFFF1, WRITE_UUID = 0xFFF2;  // the module's own service
constexpr uint32_t MODULE_OFF_AFTER_MS = 5000;  // the game polls its module every few ms while it waits for a central: silent this long = switched off
constexpr int RADIO_QUEUE = 48, GAME_QUEUE = 48;
constexpr uint8_t EVENT_CONNECTED[3] = {0x26, 0xFF, 0x11}, EVENT_GONE[3] = {0x26, 0xFF, 0x19};

struct Message {
  uint8_t length;
  uint8_t bytes[MEETS_MODULE_MAX];
};

MeetsModule *modulePtr = nullptr;  // in PSRAM, like the queue below: internal memory is what the radio is short of
#define module (*modulePtr)
QueueHandle_t fromRadio;        // messages for the game, put there by the Bluetooth task
Message *fromGame = nullptr;    // messages the game wrote during a tick, dealt with after it (this thread only)
int fromGameCount = 0;
char advertisedName[30] = "TMGC_meets";
BLEServer *server = nullptr;
BLEService *service = nullptr;  // the library never frees these (not even with the server): radioDown deletes the characteristics
BLECharacteristic *notifyCharacteristic = nullptr, *writeCharacteristic = nullptr;
MeetsCore *corePtr = nullptr;
uint32_t linkEndedMs = 0;        // the last time a link ended (the Bluetooth task may still be busy with it for a moment)
constexpr uint32_t DOWN_AFTER_LINK_MS = 3000;
// What the radio takes from internal memory (board, 2026-11-21): one piece of 0x7800 = 30,720 bytes for the controller's exchange
// memory (with 30,708 the controller hung) and about 74.5 KB in all
constexpr size_t RADIO_PIECE_NEEDED = 0x7800 + 64;
constexpr size_t RADIO_MEMORY_NEEDED = 80 * 1024;
volatile bool connected = false;
volatile uint16_t connHandle = 0;  // the central's connection (NimBLE), for sending to it
bool radioUp = false, advertising = false;
// The radio starts when the game switches its module on and stays up between visits (only the advertising stops and a link is
// dropped). It is shut down only once the toy itself has gone to sleep, with no link and nothing advertising, so the board can
// light-sleep again (this SDK's controller has no sleep mode of its own: CONFIG_BT_CTRL_MODEM_SLEEP is off). Shutting it down used to
// lose 1.7 KB of internal memory each time: the library leaves the service and characteristic objects behind (radioDown frees them),
// and doing it with a link still up crashed the board (2026-11-21), hence the conditions.
bool radioFailed = false;  // the radio could not start: not tried again until the game has switched its module off and on
bool resetSeen = false;    // the game reset its module (set inside a tick, dealt with after it)
// The game sends its data one message at a time and waits for "26 22 00" (meets_module_delivered) before the next: a message the
// radio could not take yet (no buffer) waits here and is tried again.
Message pendingNotify;
bool notifyPending = false;
uint32_t notifyRetryMs = 0;
uint32_t seenBytes = 0, lastByteMs = 0, lostForGame = 0;
// Serial R (meetsBleSelfTest): the radio started and stopped this many more times by the board itself, one step per tick
int selfTestLeft = 0, selfTestRounds = 0, selfTestStep = 0;
uint32_t selfTestAtMs = 0;
size_t selfTestFirstFree = 0, selfTestFirstLargest = 0;

// The Bluetooth task waits up to a second for room: a write from the central is answered only once its data is queued, so a fast
// central is slowed to the game's pace instead of losing bytes, and a link's end is not lost behind a full queue either.
void toGame(const uint8_t *bytes, size_t length, uint32_t waitMs = 1000) {  // from any task
  Message m;
  m.length = (uint8_t)length;
  memcpy(m.bytes, bytes, length);
  if (fromRadio && xQueueSend(fromRadio, &m, pdMS_TO_TICKS(waitMs)) != pdTRUE)
    lostForGame = lostForGame + 1;
}

class ServerEvents : public BLEServerCallbacks {  // the NimBLE forms (the library calls both forms: only these are used)
  void onConnect(BLEServer *, ble_gap_conn_desc *desc) override {
    connHandle = desc ? desc->conn_handle : 0;
    connected = true;
    toGame(EVENT_CONNECTED, sizeof EVENT_CONNECTED);
  }
  void onDisconnect(BLEServer *, ble_gap_conn_desc *) override {
    connected = false;
    toGame(EVENT_GONE, sizeof EVENT_GONE);
  }
};

// Write timing (Bluetooth task), summed up every 5 s by meetsBleTick while a central is connected: how far apart the central's writes
// come (in link intervals too), how long each takes here (its reply waits for that), how full the queues got. A DOWNLOAD took 1:47
// on the board against about a minute with a real Meets (30 November): these show where the rest goes.
volatile uint32_t writeCount = 0, writeGapSumUs = 0, writeGapMaxUs = 0, writeGapMinUs = UINT32_MAX, writeTakeSumUs = 0, writeTakeMaxUs = 0;
volatile uint32_t writeGapsIn[6] = {};  // gaps of 1, 2, 3, 4, 5+ intervals ([0]: less than one)
volatile uint32_t radioQueueMax = 0, linkIntervalUs = 0;
int64_t lastWriteUs = 0;

class WriteEvents : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *characteristic) override {  // what the central wrote: to the game as data, 30 bytes a message at most
    const int64_t t0 = esp_timer_get_time();
    if (lastWriteUs && t0 - lastWriteUs < 2000000) {
      const uint32_t gap = (uint32_t)(t0 - lastWriteUs);
      writeGapSumUs = writeGapSumUs + gap;
      if (gap > writeGapMaxUs)
        writeGapMaxUs = gap;
      if (gap < writeGapMinUs)
        writeGapMinUs = gap;
      if (linkIntervalUs) {
        uint32_t n = (gap + linkIntervalUs / 2) / linkIntervalUs;
        writeGapsIn[n > 5 ? 5 : n] = writeGapsIn[n > 5 ? 5 : n] + 1;
      }
    }
    lastWriteUs = t0;
    const uint8_t *data = characteristic->getData();
    size_t left = characteristic->getLength();
    while (data && left) {
      const size_t part = left < MEETS_MODULE_MAX - 2 ? left : MEETS_MODULE_MAX - 2;
      uint8_t message[MEETS_MODULE_MAX] = {0x22, (uint8_t)part};
      memcpy(message + 2, data, part);
      toGame(message, part + 2);
      data += part;
      left -= part;
    }
    const uint32_t waiting = fromRadio ? (uint32_t)uxQueueMessagesWaiting(fromRadio) : 0;
    if (waiting > radioQueueMax)
      radioQueueMax = waiting;
    const uint32_t took = (uint32_t)(esp_timer_get_time() - t0);
    writeTakeSumUs = writeTakeSumUs + took;
    if (took > writeTakeMaxUs)
      writeTakeMaxUs = took;
    writeCount = writeCount + 1;
  }
};

ServerEvents serverEvents;
WriteEvents writeEvents;

void printBytes(const char *what, const uint8_t *bytes, int length) {
  Serial.printf("[meets-ble] %s", what);
  for (int i = 0; i < length; i++)
    Serial.printf(" %02x", bytes[i]);
  Serial.println();
}

void memoryLine(const char *when) {
  Serial.printf("[meets-ble] %s: internal memory free %u, largest block %u\n", when, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
}

void advertiseStart() {
  if (radioFailed)
    return;
  if (!radioUp) {
    const uint32_t t0 = millis();
    memoryLine("before the radio starts");
    // The controller needs one ~30.7 KB piece of internal memory and asserts (board restart) when it is missing (2026-11-21): without
    // such a piece the radio is not tried, the game goes on as with no module
    if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) < RADIO_PIECE_NEEDED ||
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < RADIO_MEMORY_NEEDED) {
      radioFailed = true;
      memoryLine("the radio is NOT started (not enough internal memory)");
      return;
    }
    if (!BLEDevice::init(advertisedName) || !BLEDevice::getInitialized()) {
      // not enough internal memory for the Bluetooth controller (2026-11-21: the first try on the board crashed here, on a server that
      // was never made): the game goes on without a radio, nobody connects and it gives up as it does with no module
      radioFailed = true;
      server = nullptr;
      memoryLine("the radio could NOT start");
      return;
    }
    // The server, service and characteristics (and the tables service->start() builds for NimBLE) are made in PSRAM: the library never
    // frees the service and those tables, and in internal memory each radio start left them in the middle of the free space, so the
    // largest free piece shrank with every visit + sleep (81.9 KB, then 36.8 KB, then 34.8 KB on the board, 2026-11-21). Plain
    // malloc() takes PSRAM from 16 bytes up while they are made; NimBLE's own memory asks for internal memory explicitly.
    heap_caps_malloc_extmem_enable(16);
    server = BLEDevice::createServer();
    if (!server) {
      heap_caps_malloc_extmem_enable(CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL);
      BLEDevice::deinit(false);
      radioFailed = true;
      memoryLine("the radio could NOT start (no server)");
      return;
    }
    server->setCallbacks(&serverEvents);
    server->advertiseOnDisconnect(false);  // the game decides
    service = server->createService(BLEUUID(SERVICE_UUID));
    notifyCharacteristic = service->createCharacteristic(BLEUUID(NOTIFY_UUID), BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
    writeCharacteristic =
      service->createCharacteristic(BLEUUID(WRITE_UUID), BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR);
    writeCharacteristic->setCallbacks(&writeEvents);
    service->start();
    heap_caps_malloc_extmem_enable(CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL);  // back to the usual: below 4 KB from internal memory
    radioUp = true;
    Serial.printf("[meets-ble] radio on in %lu ms\n", (unsigned long)(millis() - t0));
    memoryLine("with the radio on");
  }
  BLEAdvertising *advertisement = BLEDevice::getAdvertising();
  BLEAdvertisementData data;  // the name in the advertisement itself: MyMeets looks for it there
  data.setFlags(0x06);
  data.setName(advertisedName);
  data.setCompleteServices(BLEUUID(SERVICE_UUID));
  advertisement->setAdvertisementData(data);
  advertising = advertisement->start();
  Serial.printf("[meets-ble] advertising as \"%s\": %s\n", advertisedName, advertising ? "on" : "FAILED");
}

// The game is done with its module (or reset it): no more advertising, and a link it had is dropped. The radio itself stays up.
void radioIdle(const char *why) {
  radioFailed = false;
  if (!radioUp)
    return;
  const bool wasBusy = advertising || connected;
  if (advertising)
    BLEDevice::getAdvertising()->stop();
  if (connected && server)
    server->disconnect(connHandle);
  advertising = false;
  if (wasBusy)
    Serial.printf("[meets-ble] advertising off (%s)\n", why);
}

// The whole radio off, its memory back (BLEDevice::deinit keeps only the controller's static memory, which a later init needs). Only
// while nothing uses it: called when the toy sleeps.
void radioDown(const char *why = "radio off, the toy is asleep") {
  BLEDevice::deinit(false);
  delete notifyCharacteristic;  // after deinit: nothing points at them any more
  delete writeCharacteristic;
  delete service;  // its semaphores and the tables it built for NimBLE (see the includes)
  notifyCharacteristic = writeCharacteristic = nullptr;
  service = nullptr;
  server = nullptr;
  radioUp = advertising = connected = false;
  memoryLine(why);
}

// A whole message from the game (called inside a tick: only noted here)
void onMessage(MeetsModule *, void *, const uint8_t *bytes, int length) {
  if (fromGameCount < GAME_QUEUE) {
    fromGame[fromGameCount].length = (uint8_t)length;
    memcpy(fromGame[fromGameCount].bytes, bytes, (size_t)length);
    fromGameCount++;
  }
}

void handleFromGame(const Message &m) {
  const uint8_t *b = m.bytes;
  if (selfTestLeft) {  // the game wants its module: the self-test gives way (the radio is left as the game needs it)
    selfTestLeft = 0;
    if (radioUp && selfTestStep == 1)
      radioIdle("self-test stopped: the game uses its module");
    Serial.println("[meets-ble] self-test stopped: the game uses its module");
  }
  if (b[0] == 0x22 && m.length >= 2) {  // data for the central: sent in meetsBleTick (sendPending), confirmed to the game once out
    if (notifyPending)
      Serial.println("[meets-ble] the game sent data before the last went out (dropped)");
    pendingNotify = m;
    notifyPending = true;
    notifyRetryMs = 0;
    return;
  }
  if (b[0] == 0x55)  // start-up memory writes
    return;
  printBytes("command:", b, m.length);
  if (b[0] != 0x25 || m.length < 3)
    return;
  if (b[1] == 0x31) {  // the name
    const int length = b[2] < (int)sizeof advertisedName - 1 ? b[2] : (int)sizeof advertisedName - 1;
    if (length <= m.length - 3) {
      memcpy(advertisedName, b + 3, (size_t)length);
      advertisedName[length] = 0;
    }
  } else if (b[1] == 0x3E && m.length >= 4) {  // advertising on / off
    if (b[3])
      advertiseStart();
    else if (radioUp) {
      BLEDevice::getAdvertising()->stop();
      advertising = false;
      Serial.println("[meets-ble] advertising off");
    }
  } else if (b[1] == 0x40 && m.length >= 11) {  // the link's timing: interval min / max (1.25 ms), latency, timeout (10 ms)
    // The game asks for this right after a central connects (25 40 08: 10-20 ms, latency 0, 6 s). Ignored until 30 November, the
    // link kept the central's own interval: a DOWNLOAD (43.5 KB in 20-byte writes) took 3 min 36 s at ~10 writes/s, against about a
    // minute with a real Meets. The central may still say no; meetsBleTick prints what the link runs at.
    // The fastest end of what the game allows is asked for (min = max): a central already inside the range (Windows kept 18.75 ms of
    // 10-20) has no reason to change otherwise.
    if (radioUp && connected) {
      ble_gap_upd_params params = {};
      params.itvl_min = (uint16_t)(b[3] | b[4] << 8);
      params.itvl_max = params.itvl_min;
      params.latency = (uint16_t)(b[7] | b[8] << 8);
      params.supervision_timeout = (uint16_t)(b[9] | b[10] << 8);
      const bool sane = params.itvl_min >= 6 && params.itvl_min <= params.itvl_max && params.itvl_max <= 3200 &&
                        params.latency <= 499 && params.supervision_timeout >= 10 && params.supervision_timeout <= 3200;
      const int rc = sane ? ble_gap_update_params(connHandle, &params) : -1;
      Serial.printf("[meets-ble] link timing asked: interval %.2f-%.2f ms, latency %u, timeout %u ms: %s (%d)\n", params.itvl_min * 1.25f,
                    params.itvl_max * 1.25f, (unsigned)params.latency, (unsigned)params.supervision_timeout * 10,
                    rc == 0 ? "requested" : sane ? "NOT requested" : "out of range, ignored", rc);
    }
  } else if (b[1] == 0x5F) {  // drop the connection
    if (radioUp && connected && server)
      server->disconnect(connHandle);
  }
}

// The game's data message waiting to go out: sent, then confirmed to the game (26 22 00). Nobody to send it to: confirmed and dropped,
// so the game does not wait for ever. The radio had no buffer for it: tried again 5 ms later.
void sendPending(uint32_t ms) {
  if (!notifyPending || (notifyRetryMs && (int32_t)(ms - notifyRetryMs) < 0))
    return;
  const uint8_t *b = pendingNotify.bytes;
  const int length = b[1] <= pendingNotify.length - 2 ? b[1] : pendingNotify.length - 2;
  if (!connected || !notifyCharacteristic) {
    printBytes("to central (nobody connected, dropped):", b + 2, length);
  } else {
    // Straight to NimBLE with a buffer of its own: the library's notify() goes through setValue(), which frees the characteristic's
    // stored value on this thread while the Bluetooth task may be reading it
    os_mbuf *om = ble_hs_mbuf_from_flat(b + 2, (uint16_t)length);
    const int rc = om ? ble_gatts_notify_custom(connHandle, notifyCharacteristic->getHandle(), om) : BLE_HS_ENOMEM;
    if (rc == BLE_HS_ENOMEM) {  // no room in the radio's buffers: again soon (NimBLE has freed om)
      notifyRetryMs = (ms + 5) | 1;
      return;
    }
    if (rc)
      Serial.printf("[meets-ble] notification NOT sent (NimBLE error %d)\n", rc);
    else
      printBytes("to central:", b + 2, length);
  }
  notifyPending = false;
  meets_module_delivered(&module);
}

void onModuleReset(MeetsCore *, void *) {  // inside a tick: the model starts afresh now, the radio follows after the tick
  meets_module_reset(&module);
  notifyPending = false;
  resetSeen = true;
}

uint8_t onModuleByte(MeetsCore *, void *, uint8_t out) {
  return meets_module_byte(&module, out);
}

}  // namespace

void meetsBleAttach(MeetsCore *core) {
  if (!fromRadio)
    fromRadio = xQueueCreate(RADIO_QUEUE, sizeof(Message));
  if (!modulePtr)
    modulePtr = (MeetsModule *)heap_caps_malloc(sizeof(MeetsModule), MALLOC_CAP_SPIRAM);
  if (!fromGame)
    fromGame = (Message *)heap_caps_malloc(GAME_QUEUE * sizeof(Message), MALLOC_CAP_SPIRAM);
  if (!fromRadio || !modulePtr || !fromGame) {  // no module then: the game's port reads 0, as before there was one
    Serial.println("[meets-ble] no memory for the module");
    return;
  }
  memset(&module, 0, sizeof module);
  meets_module_reset(&module);
  module.on_message = onMessage;
  corePtr = core;
  core->on_module = onModuleByte;
  core->on_module_reset = onModuleReset;
}

// One step of the self-test: 0 = start the radio and advertise, 1 = (0.5 s later) advertising off, 2 = (0.3 s later) radio down and
// the memory line, then 0.3 s before the next round
void selfTestStepNow(uint32_t ms) {
  if ((int32_t)(ms - selfTestAtMs) < 0)
    return;
  if (selfTestStep == 0) {
    Serial.printf("[meets-ble] self-test round %d of %d\n", selfTestRounds - selfTestLeft + 1, selfTestRounds);
    advertiseStart();
    if (!radioUp) {  // refused (not enough memory) or failed: the line above says which
      Serial.printf("[meets-ble] self-test ended: the radio did not start in round %d\n", selfTestRounds - selfTestLeft + 1);
      radioFailed = false;
      selfTestLeft = 0;
      return;
    }
    selfTestStep = 1;
    selfTestAtMs = ms + 500;
  } else if (selfTestStep == 1) {
    radioIdle("self-test");
    selfTestStep = 2;
    selfTestAtMs = ms + 300;
  } else {
    radioDown("self-test: radio off");
    selfTestStep = 0;
    selfTestAtMs = ms + 300;
    if (--selfTestLeft == 0)
      Serial.printf("[meets-ble] self-test done, %d rounds: internal memory free %u -> %u, largest block %u -> %u\n", selfTestRounds,
                    (unsigned)selfTestFirstFree, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)selfTestFirstLargest,
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
  }
}

void meetsBleSelfTest(int rounds) {
  if (selfTestLeft) {
    Serial.println("[meets-ble] self-test already running");
    return;
  }
  if (radioUp || notifyPending) {  // the game used its module since the last sleep: the radio is the game's until the toy sleeps
    Serial.println("[meets-ble] self-test NOT started: the radio is up (the game used it; it goes off once the toy is asleep)");
    return;
  }
  selfTestRounds = selfTestLeft = rounds;
  selfTestStep = 0;
  selfTestAtMs = millis();
  selfTestFirstFree = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  selfTestFirstLargest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
  Serial.printf("[meets-ble] self-test: the radio on and off %d times\n", rounds);
}

void meetsBleTick(uint32_t ms) {
  if (!fromRadio || !modulePtr || !fromGame)
    return;
  Message m;
  // What the radio has for the game, as much as the module's own queue has room for: the rest waits in fromRadio (and a full fromRadio
  // holds the central's next write back, see toGame) instead of being lost
  while ((module.qtail + 1) % MEETS_MODULE_QUEUE != module.qhead && xQueueReceive(fromRadio, &m, 0) == pdTRUE) {
    printBytes(m.bytes[0] == 0x22 ? "from central:" : "event:", m.bytes[0] == 0x22 ? m.bytes + 2 : m.bytes, m.bytes[0] == 0x22 ? m.length - 2 : m.length);
    if (m.bytes[0] == 0x26)  // a link began or ended
      linkEndedMs = ms;
    if (!meets_module_queue(&module, m.bytes, m.length))
      lostForGame = lostForGame + 1;
  }
  if (resetSeen) {  // the module was reset: a link it had is gone, and the game starts it up again (advertising on comes with that)
    resetSeen = false;
    radioIdle("the game reset its module");
  }
  const int count = fromGameCount;  // what the game wrote in the ticks since
  for (int i = 0; i < count; i++)
    handleFromGame(fromGame[i]);
  fromGameCount = 0;
  if (selfTestLeft) {  // nothing else of the radio's while it runs (the game is not using its module)
    selfTestStepNow(ms);
    return;
  }
  sendPending(ms);
  // The link's timing (interval, latency) and packet size whenever they change: what the central agreed to
  static uint16_t shownInterval = 0, shownLatency = 0, shownMtu = 0;
  static uint32_t linkCheckMs = 0;
  if (!connected || !radioUp) {
    shownInterval = shownLatency = shownMtu = 0;
  } else if (ms - linkCheckMs >= 250) {
    linkCheckMs = ms;
    ble_gap_conn_desc desc;
    const uint16_t mtu = ble_att_mtu(connHandle);
    if (ble_gap_conn_find(connHandle, &desc) == 0 &&
        (desc.conn_itvl != shownInterval || desc.conn_latency != shownLatency || mtu != shownMtu)) {
      shownInterval = desc.conn_itvl;
      linkIntervalUs = desc.conn_itvl * 1250u;
      shownLatency = desc.conn_latency;
      shownMtu = mtu;
      Serial.printf("[meets-ble] link: interval %.2f ms, latency %u, timeout %u ms, MTU %u\n", desc.conn_itvl * 1.25f,
                    (unsigned)desc.conn_latency, (unsigned)desc.supervision_timeout * 10, (unsigned)mtu);
    }
  }
  // The write timing summed up (see WriteEvents), and the most messages the game's module queue held
  static uint32_t moduleQueueMax = 0, timingShownMs = 0;
  const uint32_t moduleWaiting = (uint32_t)((module.qtail - module.qhead + MEETS_MODULE_QUEUE) % MEETS_MODULE_QUEUE);
  if (moduleWaiting > moduleQueueMax)
    moduleQueueMax = moduleWaiting;
  if (!connected) {
    timingShownMs = ms;
    lastWriteUs = 0;
  } else if (ms - timingShownMs >= 5000) {
    timingShownMs = ms;
    const uint32_t n = writeCount;
    if (n) {
      const uint32_t gaps = n > 1 ? n - 1 : 1;
      Serial.printf("[meets-ble] writes %u in 5 s: gap avg %.1f ms (min %.1f, max %.1f), in intervals <1:%u 1:%u 2:%u 3:%u 4:%u 5+:%u; "
                    "taken here avg %.2f ms (max %.1f); queues at most: radio %u/%d, module %u/%d\n",
                    (unsigned)n, writeGapSumUs / 1000.0f / gaps, writeGapMinUs == UINT32_MAX ? 0 : writeGapMinUs / 1000.0f,
                    writeGapMaxUs / 1000.0f, (unsigned)writeGapsIn[0], (unsigned)writeGapsIn[1], (unsigned)writeGapsIn[2],
                    (unsigned)writeGapsIn[3], (unsigned)writeGapsIn[4], (unsigned)writeGapsIn[5], writeTakeSumUs / 1000.0f / n,
                    writeTakeMaxUs / 1000.0f, (unsigned)radioQueueMax, RADIO_QUEUE, (unsigned)moduleQueueMax, MEETS_MODULE_QUEUE - 1);
    }
    writeCount = writeGapSumUs = writeGapMaxUs = writeTakeSumUs = writeTakeMaxUs = radioQueueMax = 0;
    writeGapMinUs = UINT32_MAX;
    for (int i = 0; i < 6; i++)
      writeGapsIn[i] = 0;
    moduleQueueMax = 0;
  }
  if (lostForGame) {
    Serial.printf("[meets-ble] %u messages for the game LOST (queue full)\n", (unsigned)lostForGame);
    lostForGame = 0;
  }
  if (module.bytes != seenBytes) {
    seenBytes = module.bytes;
    lastByteMs = ms;
  } else if (!connected && (advertising || radioFailed || (module.status & ~0x0004) != 0x8040) && ms - lastByteMs > MODULE_OFF_AFTER_MS) {
    // (never while a central is connected: the game goes quiet for a second or more while it works on a visitor, and cutting the
    // link then was what the web page reported as "disconnected before completion"; a link ends by the game's 25 5F, the central,
    // or the game resetting its module)  // the game has switched its module off
    radioIdle("the game stopped using its module");
    meets_module_reset(&module);
  }
  // The toy asleep (it switched itself off): nothing can use the module now. A link still up is dropped first; once none has been
  // up for a while and nothing advertises, the radio goes off so the board can light-sleep. The next VISIT starts it again.
  if (radioUp && corePtr && corePtr->powered_off) {
    if (advertising || connected) {
      radioIdle("the toy is asleep");
    } else if (ms - linkEndedMs > DOWN_AFTER_LINK_MS && !notifyPending) {
      radioDown();
      meets_module_reset(&module);
    }
  }
}

bool meetsBleBusy() {
  return radioUp;  // the board does not light-sleep with the radio on (the controller here cannot sleep): radioDown comes first
}
#endif  /* TAMA_HAS_MEETS_BLUETOOTH */
