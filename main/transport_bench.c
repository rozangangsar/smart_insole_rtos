/* Dedicated bench image. Reuse the production acquisition and 50-byte encoder. */
#define app_main production_app_main
#include "smart_insole_rtos.c"
#undef app_main

#define BENCH_PORT 9010
#define TRIAL_SLOTS 3000u

static int bench_socket(int kind)
{
    int fd = socket(AF_INET, kind, 0);
    struct sockaddr_in local = {.sin_family=AF_INET, .sin_port=htons(BENCH_PORT),
                                .sin_addr.s_addr=htonl(INADDR_ANY)};
    if (fd >= 0 && bind(fd,(struct sockaddr *)&local,sizeof(local)) == 0 &&
        (kind != SOCK_STREAM || listen(fd,1) == 0)) return fd;
    if (fd >= 0) close(fd);
    return -1;
}

static void bench_run(int fd, const struct sockaddr_in *peer)
{
    sensor_sample_t sample;
    uint32_t first=0, taken=0, sent=0;
    xQueueReset(network_queue);
    while (xQueueReceive(network_queue,&sample,pdMS_TO_TICKS(2000)) == pdPASS) {
        if (!taken) first=sample.seq;
        uint32_t slot=sample.seq-first;
        if (slot >= TRIAL_SLOTS) break;
        taken++;
        ble_sensor_packet_t frame=encode_sample(&sample);
        if (peer) {
            if (sendto(fd,&frame,sizeof(frame),0,(const struct sockaddr *)peer,sizeof(*peer)) == sizeof(frame)) sent++;
        } else {
            size_t offset=0;
            while (offset<sizeof(frame)) {
                int n=send(fd,((const char *)&frame)+offset,sizeof(frame)-offset,0);
                if (n<=0) goto finished;
                offset+=n;
            }
            sent++;
        }
        if (slot+1==TRIAL_SLOTS) break;
    }
finished:
    ESP_LOGI(TAG,"BENCH_END proto=%s first=%" PRIu32 " slots=%u dequeued=%" PRIu32 " sent=%" PRIu32,
             peer?"UDP":"TCP",first,TRIAL_SLOTS,taken,sent);
}

void app_main(void)
{
    ESP_LOGI(TAG,"BENCH_BOOT %s UDP/TCP port %d frame=50",DEVICE_SIDE,BENCH_PORT);
    ESP_ERROR_CHECK(nvs_flash_init());
    current_mode=MODE_WIFI; /* Acquisition feeds the same queue for both trials. */
    sensor_ready_event=xEventGroupCreate();
    xTaskCreatePinnedToCore(sensor_setup_task,"sensor_setup",4096,NULL,5,NULL,1);
    xEventGroupWaitBits(sensor_ready_event,BIT0,pdFALSE,pdTRUE,portMAX_DELAY);
    wifi_init_sta();
    int u=bench_socket(SOCK_DGRAM), t=bench_socket(SOCK_STREAM);
    if (u<0 || t<0) {ESP_LOGE(TAG,"BENCH bind failed");return;}
    for (;;) {
        fd_set ready; FD_ZERO(&ready); FD_SET(u,&ready); FD_SET(t,&ready);
        if (select((u>t?u:t)+1,&ready,NULL,NULL,NULL)<=0) continue;
        struct sockaddr_in peer; socklen_t size=sizeof(peer);
        if (FD_ISSET(t,&ready)) {
            int client=accept(t,(struct sockaddr *)&peer,&size);
            if(client>=0){
                struct timeval timeout={.tv_sec=2};
                setsockopt(client,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
                bench_run(client,NULL);close(client);
            }
        } else {
            char buf[16];int n=recvfrom(u,buf,sizeof(buf),0,(struct sockaddr *)&peer,&size);
            if(n==5 && memcmp(buf,"START",5)==0) bench_run(u,&peer);
        }
    }
}
