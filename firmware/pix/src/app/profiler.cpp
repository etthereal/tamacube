#include "profiler.h"

#include <driver/gptimer.h>
#include <soc/assist_debug_reg.h>
#include <soc/system_reg.h>

constexpr uint32_t SAMPLES = 30000;  // 3 s at 10 kHz
constexpr uint32_t PERIOD_US = 100;
constexpr int TOP = 30, TOP_BLOCKS = 200;  // blocks are 64 bytes: enough of them to add up by function on the PC

// Region bounds from the linker: hot.ld defines the core's IRAM section's; the IDF's script the rest.
extern "C" int _iram_pix_start, _iram_pix_end, _iram_text_start, _iram_text_end, _pix_ppu_picture_start, _pix_ppu_picture_end;
constexpr uint32_t IRAM_SEG_START = 0x40374000;  // iram0_0_seg's origin (memory.ld): the vectors come first

static uint32_t *pcs = nullptr;  // PSRAM
static uint8_t *who = nullptr;   // 0 the loop task, 1 core 1's idle task, 2 another task
static volatile uint32_t count = 0;
static volatile bool collecting = false, done = false;
static gptimer_handle_t timer = nullptr;
static TaskHandle_t loopHandle = nullptr, idleHandle = nullptr;

static bool IRAM_ATTR onSample(gptimer_handle_t, const gptimer_alarm_event_data_t *, void *) {
  if (!collecting)
    return false;
  const uint32_t n = count;
  if (n >= SAMPLES) {
    collecting = false;
    done = true;
    return false;
  }
  pcs[n] = REG_READ(ASSIST_DEBUG_CORE_1_RCD_PDEBUGPC_REG);
  const TaskHandle_t t = xTaskGetCurrentTaskHandleForCore(1);
  who[n] = t == loopHandle ? 0 : t == idleHandle ? 1 : 2;
  count = n + 1;
  return false;
}

// The timer's interrupt is allocated on the core that sets it up: a short task on core 0 does that.
static void setupOnCore0(void *done) {
  gptimer_config_t config = {};
  config.clk_src = GPTIMER_CLK_SRC_DEFAULT;
  config.direction = GPTIMER_COUNT_UP;
  config.resolution_hz = 1000000;
  bool ok = gptimer_new_timer(&config, &timer) == ESP_OK;
  gptimer_event_callbacks_t callbacks = {};
  callbacks.on_alarm = onSample;
  ok = ok && gptimer_register_event_callbacks(timer, &callbacks, nullptr) == ESP_OK && gptimer_enable(timer) == ESP_OK;
  gptimer_alarm_config_t alarm = {};
  alarm.alarm_count = PERIOD_US;
  alarm.reload_count = 0;
  alarm.flags.auto_reload_on_alarm = true;
  ok = ok && gptimer_set_alarm_action(timer, &alarm) == ESP_OK && gptimer_start(timer) == ESP_OK;
  if (!ok)
    Serial.println("[prof] no timer");
  *(volatile bool *)done = true;
  vTaskDelete(nullptr);
}

bool profilerBusy() {
  return collecting;
}

void profilerStart(TaskHandle_t loopTask) {
  if (collecting)
    return;
  if (!pcs)
    pcs = (uint32_t *)heap_caps_malloc(SAMPLES * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
  if (!who)
    who = (uint8_t *)heap_caps_malloc(SAMPLES, MALLOC_CAP_SPIRAM);
  if (!pcs || !who) {
    Serial.println("[prof] no memory");
    return;
  }
  // The debug block records core 1's PC (as the Smart's hang record does).
  REG_SET_BIT(SYSTEM_CPU_PERI_CLK_EN_REG, SYSTEM_CLK_EN_ASSIST_DEBUG);
  REG_CLR_BIT(SYSTEM_CPU_PERI_RST_EN_REG, SYSTEM_RST_EN_ASSIST_DEBUG);
  REG_WRITE(ASSIST_DEBUG_CORE_1_RCD_PDEBUGENABLE_REG, ASSIST_DEBUG_CORE_1_RCD_PDEBUGENABLE);
  REG_WRITE(ASSIST_DEBUG_CORE_1_RCD_RECORDING_REG, ASSIST_DEBUG_CORE_1_RCD_RECORDING);
  loopHandle = loopTask;
  idleHandle = xTaskGetIdleTaskHandleForCore(1);
  count = 0;
  done = false;
  if (!timer) {
    volatile bool ready = false;
    xTaskCreatePinnedToCore(setupOnCore0, "prof", 3072, (void *)&ready, 3, nullptr, 0);
    for (int i = 0; i < 100 && !ready; i++)
      delay(1);
  }
  collecting = true;
  Serial.printf("[prof] sampling core 1 for %u s ...\n", (unsigned)(SAMPLES * PERIOD_US / 1000000));
}

struct Hit {
  uint32_t key, n;
};

// The most frequent keys among n sorted ones, into top (at most max); returns how many.
static int topOf(const uint32_t *sorted, uint32_t n, Hit *top, int max) {
  int used = 0;
  for (uint32_t i = 0; i < n;) {
    uint32_t j = i;
    while (j < n && sorted[j] == sorted[i])
      j++;
    const Hit h = {sorted[i], j - i};
    if (used < max || h.n > top[used - 1].n) {
      int at = used < max ? used++ : max - 1;
      while (at > 0 && top[at - 1].n < h.n) {
        top[at] = top[at - 1];
        at--;
      }
      top[at] = h;
    }
    i = j;
  }
  return used;
}

static void line(const char *text) {
  Serial.println(text);
  delay(2);  // the USB port drops what does not fit (the app never waits on it)
}

void profilerPoll() {
  if (!done)
    return;
  done = false;
  const uint32_t n = count;
  const uint32_t pixA = (uint32_t)&_iram_pix_start, pixB = (uint32_t)&_iram_pix_end;
  const uint32_t idfA = (uint32_t)&_iram_text_start, idfB = (uint32_t)&_iram_text_end;
  enum { R_PIX, R_IDF_IRAM, R_VECTORS, R_FLASH, R_ROM, R_OTHER, R_COUNT };
  static const char *const NAMES[R_COUNT] = {"core IRAM (.iram_pix)", "IDF IRAM", "vectors / exceptions (window spills)",
                                             "flash code", "ROM", "other"};
  uint32_t region[R_COUNT] = {}, task[3] = {}, pictureSamples = 0;
  const uint32_t picA = (uint32_t)&_pix_ppu_picture_start, picB = (uint32_t)&_pix_ppu_picture_end;
  for (uint32_t i = 0; i < n; i++) {
    const uint32_t pc = pcs[i];
    const int r = pc >= pixA && pc < pixB                ? R_PIX
                  : pc >= IRAM_SEG_START && pc < idfA    ? R_VECTORS
                  : pc >= idfA && pc < idfB              ? R_IDF_IRAM
                  : pc >= 0x42000000 && pc < 0x44000000  ? R_FLASH
                  : pc >= 0x40000000 && pc < 0x40060000  ? R_ROM
                                                         : R_OTHER;
    region[r]++;
    pictureSamples += pc >= picA && pc < picB;
    task[who[i] < 3 ? who[i] : 2]++;
  }
  char text[160];
  snprintf(text, sizeof text, "[prof] %u samples of core 1 at %u us; core IRAM %08x..%08x", (unsigned)n, (unsigned)PERIOD_US,
           (unsigned)pixA, (unsigned)pixB);
  line(text);
  for (int r = 0; r < R_COUNT; r++) {
    snprintf(text, sizeof text, "[prof] region %-38s %6u  %5.1f%%", NAMES[r], (unsigned)region[r], n ? 100.0 * region[r] / n : 0.0);
    line(text);
  }
  snprintf(text, sizeof text, "[prof] task on core 1: loop %.1f%%, idle %.1f%%, other %.1f%%", n ? 100.0 * task[0] / n : 0.0,
           n ? 100.0 * task[1] / n : 0.0, n ? 100.0 * task[2] / n : 0.0);
  line(text);

  qsort(pcs, n, sizeof(uint32_t), [](const void *a, const void *b) {
    const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
  });
  static Hit top[TOP_BLOCKS];
  int k = topOf(pcs, n, top, TOP);
  for (int i = 0; i < k; i++) {
    snprintf(text, sizeof text, "[prof] pc %08x %6u  %5.2f%%", (unsigned)top[i].key, (unsigned)top[i].n, 100.0 * top[i].n / n);
    line(text);
  }
  for (uint32_t i = 0; i < n; i++)
    pcs[i] &= ~0x3fu;  // still sorted
  k = topOf(pcs, n, top, TOP_BLOCKS);
  for (int i = 0; i < k; i++) {
    snprintf(text, sizeof text, "[prof] block %08x..%08x %6u  %5.2f%%", (unsigned)top[i].key, (unsigned)(top[i].key + 0x3f),
             (unsigned)top[i].n, 100.0 * top[i].n / n);
    line(text);
  }
  // The renderer apart from the interpreter, by ppu_picture's bounds (hot.ld); counted in the first pass, before pcs[] was rounded.
  snprintf(text, sizeof text, "[prof] inside ppu_picture (%08x..%08x): %u samples, %.1f%%", (unsigned)(uint32_t)&_pix_ppu_picture_start,
           (unsigned)(uint32_t)&_pix_ppu_picture_end, (unsigned)pictureSamples, n ? 100.0 * pictureSamples / n : 0.0);
  line(text);
  line("[prof] end");
}
