#include "profiler.h"

#include <Arduino.h>
#include <driver/gptimer.h>

constexpr uint32_t MAX_SAMPLES = 30000;
constexpr uint32_t SAMPLE_PERIOD_US = 100;

static uint32_t *samples = NULL;
static volatile uint32_t sampleCount = 0;
static gptimer_handle_t timer = NULL;
static bool active = false;

static bool IRAM_ATTR onSample(gptimer_handle_t, const gptimer_alarm_event_data_t *, void *) {
  uint32_t pc;
  asm volatile("rsr.epc1 %0" : "=a"(pc));
  if (sampleCount < MAX_SAMPLES)
    samples[sampleCount++] = pc;
  return false;
}

void profilerStart() {
  if (!samples)
    samples = (uint32_t *)heap_caps_malloc(MAX_SAMPLES * 4, MALLOC_CAP_SPIRAM);
  if (!samples) {
    Serial.println("[prof] no memory");
    return;
  }
  sampleCount = 0;
  gptimer_config_t config = {};
  config.clk_src = GPTIMER_CLK_SRC_DEFAULT;
  config.direction = GPTIMER_COUNT_UP;
  config.resolution_hz = 1000000;
  gptimer_new_timer(&config, &timer);
  gptimer_event_callbacks_t callbacks = {};
  callbacks.on_alarm = onSample;
  gptimer_register_event_callbacks(timer, &callbacks, NULL);
  gptimer_enable(timer);
  gptimer_alarm_config_t alarm = {};
  alarm.alarm_count = SAMPLE_PERIOD_US;
  alarm.reload_count = 0;
  alarm.flags.auto_reload_on_alarm = true;
  gptimer_set_alarm_action(timer, &alarm);
  gptimer_start(timer);
  active = true;
}

void profilerPoll() {
  if (!active || sampleCount < MAX_SAMPLES)
    return;
  gptimer_stop(timer);
  gptimer_disable(timer);
  gptimer_del_timer(timer);
  active = false;
  Serial.printf("[prof] begin %u\n", (unsigned)sampleCount);
  for (uint32_t i = 0; i < sampleCount; i++) {
    Serial.printf("%08x\n", (unsigned)samples[i]);
    if ((i & 255) == 255)
      delay(2);
  }
  Serial.println("[prof] end");
}
