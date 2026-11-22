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

void toGame(const uint8_t *bytes, size_t length) {  // from any task
  Message m;
  m.length = (uint8_t)length;
  memcpy(m.bytes, bytes, length);
  if (fromRadio && xQueueSend(fromRadio, &m, 0) != pdTRUE)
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

class WriteEvents : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *characteristic) override {  // what the central wrote: to the game as data, 30 bytes a message at most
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
  while (xQueueReceive(fromRadio, &m, 0) == pdTRUE) {  // what the radio has for the game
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
