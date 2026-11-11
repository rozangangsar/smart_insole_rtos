from pathlib import Path
import subprocess
import os
import tempfile
root=Path(__file__).resolve().parents[1]
s=(root/'main/smart_insole_rtos.c').read_text()
functions=s[s.index('static void initialise_imu(void)'):s.index('static void initialise_fdc(void)')]
folder=Path(tempfile.mkdtemp(prefix='insole-imu-'))
code=r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <inttypes.h>
#define IMU_COUNT 6
#define ESP_OK 0
#define ESP_ERR_TIMEOUT 1
#define ESP_FAIL 2
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
typedef int esp_err_t;
static bool imu_ready;
static uint8_t imu_address;
static int64_t imu_retry_at,imu_last_fresh,now;
static int mode,init_calls;
static int64_t esp_timer_get_time(void){return now;}
static esp_err_t init_imu(uint8_t address){init_calls++;return address==0x69?ESP_OK:ESP_FAIL;}
static esp_err_t imu_read(uint8_t address,uint8_t reg,uint8_t* data,size_t count){
 assert(address==0x69);
 if(mode==2 || (mode==3&&reg==0x0c))return ESP_FAIL;
 if(reg==0x1b){*data=mode==1?0:0xc0;return ESP_OK;}
 for(size_t i=0;i<count;i++)data[i]=(uint8_t)i;
 return ESP_OK;
}
static int16_t imu_signed_le(const uint8_t* p){return (int16_t)(p[0]|p[1]<<8);}
'''+functions+r'''
int main(void){
 int16_t values[6]={0};bool valid;
 initialise_imu();assert(imu_ready&&imu_address==0x69);
 read_imu(values,&valid);assert(valid&&values[0]==256);
 mode=1;now=2000000;read_imu(values,&valid);assert(!valid&&imu_ready);
 now++;read_imu(values,&valid);assert(!valid&&!imu_ready&&imu_retry_at==7000001);
 int calls=init_calls;initialise_imu();assert(init_calls==calls);
 now=imu_retry_at;mode=0;initialise_imu();read_imu(values,&valid);assert(imu_ready&&valid);
 mode=2;read_imu(values,&valid);assert(!valid&&!imu_ready);
 now=imu_retry_at;mode=0;initialise_imu();mode=3;read_imu(values,&valid);assert(!valid&&!imu_ready);
 puts("PASS actual firmware: fresh data, 2s no-ready timeout, 5s retry backoff, successful recovery, status/data I2C errors");
}
'''
p=folder/'recovery_test.c';p.write_text(code)
subprocess.run([os.environ.get('CC', 'gcc'),'-std=c11',str(p),'-o',str(folder/'recovery_test.exe')],check=True)
subprocess.run([str(folder/'recovery_test.exe')],check=True)
