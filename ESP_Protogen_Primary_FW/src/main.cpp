#include <stdio.h>
#include <stdlib.h>
#include <string.h>
 
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
 
#include "esp_mac.h"
#include "esp_log.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_now.h"
#include "nvs_flash.h"
#include "driver/ledc.h"
#include "driver/i2c_master.h"
#include "faces/faces.h"
 
#include "hub75.h"
 
#define MAX_STACK_SIZE (2500)
#define PANEL_W (64)
#define PANEL_H (32)
#define PANEL_CNT (2)
#define DEFAULT_FAN_PWM_DUTY (13u)                              // 16 * 80% is roughly 13; Value was tested on EnginEar's fursuit
#define I2C_SCL_PIN (GPIO_NUM_18)
#define I2C_SDA_PIN (GPIO_NUM_8)
#define I2C_SCL_HZ (100000u)
 
#define REG_ENABLE     0x80
#define REG_PPULSE     0x8E
#define REG_CONTROL    0x8F
#define REG_ID         0x92
#define REG_STATUS     0x93
#define REG_PDATA      0x9C
 
#define ENABLE_PON     (1 << 0)
#define ENABLE_PEN     (1 << 2)
#define STATUS_PVALID  (1 << 1)

static Hub75Driver *hub75_driver;
 
static i2c_master_bus_handle_t i2c_bus;
static i2c_master_dev_handle_t ir_sensor;
 
static QueueHandle_t s_rx_queue;
 
static esp_err_t apds_write(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(ir_sensor, buf, 2, 100);
}
 
static esp_err_t apds_read(uint8_t reg, uint8_t *val)
{
    return i2c_master_transmit_receive(ir_sensor, &reg, 1, val, 1, 100);
}
 
static esp_err_t apds_init(void)
{
    uint8_t id;
    apds_read(REG_ID, &id);
 
    // Power on, then wait for the oscillator to start
    apds_write(REG_ENABLE, ENABLE_PON);
 
    // LED drive 100 mA, proximity gain 4x
    apds_write(REG_CONTROL, 0x04);
    // Pulse length 16 us, 10 pulses
    apds_write(REG_PPULSE, 0x89);
    // Power on + proximity enable
    apds_write(REG_ENABLE, ENABLE_PON | ENABLE_PEN);
    return ESP_OK;
}

void draw_bitmap(uint8_t x, uint8_t y, face_bitmap *bitmap){
    hub75_driver->clear();

    for(uint8_t i = 0; i < bitmap->height; i++){
        for(uint8_t j = 0; j < bitmap->width; j++){
            hub75_driver->set_pixel(
                i,
                j,
                bitmap->pixel_data[(i*bitmap->width + j)*3 + 0],
                bitmap->pixel_data[(i*bitmap->width + j)*3 + 1],
                bitmap->pixel_data[(i*bitmap->width + j)*3 + 2]
            );
        }
    }

    hub75_driver->flip_buffer();
}

void handle_esp_now_rx(uint8_t data){
    printf("data: %d\n", data);
    if(data != 0x05 && data != 0x0B){
        printf("Face received\n");
    }else if(data == 0x05){
        ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 16);
        ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
    }else{
        printf("Turn off received\n");
    }
}
 
void setup_hub75(void){
    // TODO: create Hub75Config / Hub75Driver here (see the guide).
    // Keep the HUB75 pins away from GPIO 8, 9 and 18, which this file uses
    // for I2C SDA, the fan PWM output and I2C SCL.

    Hub75Config config{};
    config.panel_width = 64;
    config.panel_height = 32;
    config.scan_wiring = Hub75ScanWiring::STANDARD_TWO_SCAN;  // Most panels
    config.shift_driver = Hub75ShiftDriver::FM6126A;          // Or GENERIC
    config.row_decoder = Hub75RowDecoder::BINARY;             // Default row addressing
    config.layout_cols = 2;
    config.layout = Hub75PanelLayout::HORIZONTAL;
    config.double_buffer = true;
    config.min_refresh_rate = 60;
    config.output_clock_speed = Hub75ClockSpeed::HZ_8M;

    config.pins.r1 = GPIO_NUM_47;
    config.pins.g1 = GPIO_NUM_21;
    config.pins.b1 = GPIO_NUM_14;
    config.pins.r2 = GPIO_NUM_45;
    config.pins.g2 = GPIO_NUM_12;
    config.pins.b2 = GPIO_NUM_48;
    config.pins.a = GPIO_NUM_6;
    config.pins.b = GPIO_NUM_7;
    config.pins.c = GPIO_NUM_3;
    config.pins.d = GPIO_NUM_39;
    config.pins.e = -1;  // Needed when the panel has more than 16 row addresses (e.g. 64 rows); -1 otherwise
    config.pins.lat = GPIO_NUM_13;
    config.pins.oe = GPIO_NUM_5;
    config.pins.clk = GPIO_NUM_15;

    hub75_driver = new Hub75Driver(config);

    if(!hub75_driver->begin()){
        abort();
    }

    hub75_driver->set_brightness(255);

    printf("LED panel set\n");
}
 
void esp_now_rx_cb(const esp_now_recv_info_t *esp_now_info, const uint8_t *data, int data_len){
    (void)esp_now_info;
    (void)data_len;
    printf("msg received %d\n", *data);
    xQueueSend(s_rx_queue, data, portMAX_DELAY);
}
 
void setup_i2c_master(void){
    esp_err_t esp_ret;
 
    // Zero-initialise and assign fields instead of using designated initializers:
    // C++ requires designated initializers to follow the struct's declaration order,
    // and that order can change between ESP-IDF versions.
    i2c_master_bus_config_t bus_cfg = {};
    bus_cfg.i2c_port = -1;
    bus_cfg.sda_io_num = I2C_SDA_PIN;
    bus_cfg.scl_io_num = I2C_SCL_PIN;
    bus_cfg.clk_source = I2C_CLK_SRC_DEFAULT;
    bus_cfg.glitch_ignore_cnt = 7;
    bus_cfg.flags.enable_internal_pullup = true;
 
    i2c_device_config_t ir_cfg = {};
    ir_cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    ir_cfg.device_address = 0x39;
    ir_cfg.scl_speed_hz = I2C_SCL_HZ;
 
    esp_ret = i2c_new_master_bus(&bus_cfg, &i2c_bus);
    if(esp_ret != ESP_OK){
        printf("Failed to initialzie I2C bus\n");
        abort();
    }
 
    esp_ret = i2c_master_bus_add_device(i2c_bus, &ir_cfg, &ir_sensor);
    if(esp_ret != ESP_OK){
        printf("Failed to initialzie APDS9960 sensor handler\n");
        abort();
    }
 
    esp_ret = apds_init();
    if(esp_ret != ESP_OK){
        printf("Failed to initialzie APDS9960 sensor\n");
        abort();
    }
}
 
void setup_wifi_soft_ap(void){
    esp_err_t esp_ret = nvs_flash_init();
    if (esp_ret == ESP_ERR_NVS_NO_FREE_PAGES || esp_ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK( nvs_flash_erase() );
        esp_ret = nvs_flash_init();
    }
 
    wifi_init_config_t wifi_config = WIFI_INIT_CONFIG_DEFAULT();
 
    esp_ret = esp_netif_init();
    if(esp_ret != ESP_OK){
        printf("Failed to initialize NETIF\n");
        abort();
    }
 
    esp_event_loop_create_default();
 
    esp_ret = esp_wifi_init(&wifi_config);
    if(esp_ret != ESP_OK){
        printf("Failed to initialize WiFi SoftAP\n");
        abort();
    }
    esp_ret = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_ret = esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    esp_ret = esp_wifi_set_channel(1, WIFI_SECOND_CHAN_NONE);
 
    esp_ret = esp_wifi_set_mode(WIFI_MODE_AP);
    if(esp_ret != ESP_OK){
        printf("Failed to set WiFi to SoftAP mode\n");
        abort();
    }
 
    // ssid/password are uint8_t arrays, so copy the text in explicitly.
    wifi_config_t ap_cfg = {};
    strncpy(reinterpret_cast<char *>(ap_cfg.ap.ssid), "Apollo proto", sizeof(ap_cfg.ap.ssid) - 1);
    ap_cfg.ap.ssid_len = static_cast<uint8_t>(strlen("Apollo proto"));
    strncpy(reinterpret_cast<char *>(ap_cfg.ap.password), "Megjegyezhetetlen98", sizeof(ap_cfg.ap.password) - 1);
    ap_cfg.ap.channel = 1;
    ap_cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap_cfg.ap.max_connection = 2;
 
    esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
    esp_ret = esp_wifi_start();
 
    if(esp_ret != ESP_OK){
        switch (esp_ret)
        {
            case ESP_ERR_WIFI_NOT_INIT:
                printf("Failed to initialize WiFi Station due to lack of esp_wifi_init\n");
                break;
            case ESP_ERR_INVALID_ARG:
                printf("Failed to initialize WiFi Station due to invalid argument\n");
                break;
            case ESP_ERR_NO_MEM:
                printf("Failed to initialize WiFi Station due to lack of memory\n");
                break;
            case ESP_ERR_WIFI_CONN:
                printf("Failed to initialize WiFi Station due to wrong STA block\n");
                break;
            default:
                printf("Failed to initialize WiFi Station due to unknown block config\n");
                break;
        }
        abort();
    }
}
 
void setup_esp_now(void){
    esp_err_t esp_ret;
 
    setup_wifi_soft_ap();
 
    esp_ret = esp_now_init();
    if(esp_ret != ESP_OK){
        printf("Failed to initalize ESP NOW\n");
        abort();
    }
 
    esp_ret = esp_now_register_recv_cb(esp_now_rx_cb);
    if(esp_ret != ESP_OK){
        printf("Failed to register ESP NOW RX callback\n");
        abort();
    }
}
 
void setup_pwm(void){
    esp_err_t esp_ret;
 
    // Field order of the original initializers did not match the LEDC structs,
    // which is a hard error in C++. Assigning by name avoids the problem.
    ledc_timer_config_t timer_cfg = {};
    timer_cfg.speed_mode = LEDC_LOW_SPEED_MODE;
    timer_cfg.duty_resolution = LEDC_TIMER_4_BIT;
    timer_cfg.timer_num = LEDC_TIMER_0;
    timer_cfg.freq_hz = 4000;
    timer_cfg.clk_cfg = LEDC_USE_XTAL_CLK;
 
    esp_ret = ledc_timer_config(&timer_cfg);
    if(esp_ret != ESP_OK){
        printf("Failed to initialize PWM timer\n");
        abort();
    }
 
    ledc_channel_config_t channel_cfg = {};
    channel_cfg.gpio_num = 9;
    channel_cfg.speed_mode = LEDC_LOW_SPEED_MODE;
    channel_cfg.channel = LEDC_CHANNEL_0;
    channel_cfg.timer_sel = LEDC_TIMER_0;
    channel_cfg.duty = 4;
    channel_cfg.hpoint = 0;
 
    esp_ret = ledc_channel_config(&channel_cfg);
    if(esp_ret != ESP_OK){
        printf("Failed to initialize PWM channel\n");
        abort();
    }
 
    printf("Successful config\n");
}
 
void app_task(void *pvParams){
    (void)pvParams;
    uint8_t esp_now_msg = 0xFF;
 
    setup_esp_now();
    setup_pwm();
    setup_i2c_master();
    setup_hub75();
 
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
 
    for(;;){
        

        if(xQueueReceive(s_rx_queue, &esp_now_msg, portMAX_DELAY)){
            if(esp_now_msg == 0x0B){
                break;
            }
            handle_esp_now_rx(esp_now_msg);
        }
    }

    for(int i = 0; i < 128; i++){
        for(int j = 0; j < 32; j++){
            hub75_driver->clear();
            hub75_driver->set_pixel(i, j, 255, 255, 255);
            hub75_driver->flip_buffer();

            vTaskDelay(100 / portTICK_PERIOD_MS);
        }
    }
 
    vTaskDelete(NULL);
}
 
extern "C" void app_main(void) {
    s_rx_queue = xQueueCreate(6, sizeof(uint8_t));
 
    xTaskCreate(
        app_task,
        "Application",
        4096,
        NULL,
        1,
        NULL
    );
}