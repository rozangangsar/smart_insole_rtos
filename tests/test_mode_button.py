"""Execute the actual firmware button task with simulated GPIO and RTOS ticks."""
from pathlib import Path
import subprocess
import os
import tempfile

root=Path(__file__).resolve().parents[1]
source=(root/'main/smart_insole_rtos.c').read_text()
task=source[source.index('static void mode_button_task('):source.index('static void mode_button_init(')]
folder=Path(tempfile.mkdtemp(prefix='insole-button-'))
test=folder/'button_test.c'
test.write_text(r'''
#include <assert.h>
#include <stdbool.h>
#include <setjmp.h>
#include <stdio.h>
typedef unsigned TickType_t;
typedef int operating_mode_t;
#define MODE_BLE 0
#define MODE_UDP 1
#define MODE_BUTTON_GPIO 13
#define MODE_HOLD_MS 2000
#define portTICK_PERIOD_MS 1
#define pdMS_TO_TICKS(ms) (ms)
#define ESP_LOGI(...) ((void)0)
static unsigned tick, scenario, switches;
static int current_mode;
static jmp_buf done;
static TickType_t xTaskGetTickCount(void) { return tick; }
static void vTaskDelay(unsigned delay) {
    tick += delay;
    if (tick >= 8000) longjmp(done, 1);
}
static int gpio_get_level(int pin) {
    if (scenario == 0) return 1; /* idle */
    if (scenario == 1) return 0; /* low throughout boot */
    if (scenario == 2) return !(tick >= 500 && tick < 1000); /* short press */
    if (scenario == 3) return tick < 500; /* held forever */
    if (scenario == 4) return !(tick >= 500 && tick < 2500); /* intentional hold/release */
    /* Brief release bounce during an otherwise held button. */
    if (tick < 500) return 1;
    if (tick < 2500) return 0;
    if (tick < 2550) return 1;
    if (tick < 3500) return 0;
    return 1;
}
static void save_mode_and_restart(operating_mode_t next) {
    assert(next == MODE_UDP);
    assert(tick >= (scenario == 5 ? 3650 : 2650));
    switches++;
    longjmp(done, 1);
}
''' +task+r'''
int main(void) {
    for (scenario=0; scenario<6; scenario++) {
        tick=0; switches=0; current_mode=MODE_BLE;
        if (!setjmp(done)) mode_button_task(NULL);
        assert(switches == (scenario>=4 ? 1 : 0));
    }
    puts("PASS actual C button task: idle, startup LOW, short press, held LOW, hold/release and release bounce");
}
''')
subprocess.run([os.environ.get('CC', 'gcc'),'-std=c11',str(test),'-o',str(folder/'button_test.exe')],check=True)
subprocess.run([str(folder/'button_test.exe')],check=True)
assert source.count('save_mode_and_restart(next);')==1
assert 'wifi_timeout_task' not in source
