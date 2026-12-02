#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include <stdio.h>
#include "esp_wifi.h"
#include "esp_now.h"
#include "nvs_flash.h"
#include "driver/ledc.h"
#include "driver/i2c_master.h"

#define MAX_STACK_SIZE (2500)
#define PANEL_W (64)
#define PANEL_H (32)
#define PANEL_CNT (2)
#define DEFAULT_FAN_PWM_DUTY (13u)                              // 16 * 80% is roughly 13; Value was tested on EnginEar's fursuit
#define I2C_SCL_PIN (18)
#define I2C_SDA_PIN (8)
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


static const i2c_master_bus_config_t bus_cfg = {
    .scl_io_num = I2C_SCL_PIN,
    .sda_io_num = I2C_SDA_PIN,
    .clk_source = I2C_CLK_SRC_DEFAULT,
    .flags.enable_internal_pullup = true,
    .glitch_ignore_cnt = 7,
    .i2c_port = -1,
};

static const i2c_device_config_t ir_cfg = {
    .dev_addr_length = I2C_ADDR_BIT_LEN_7,
    .device_address = 0x39,
    .scl_speed_hz = I2C_SCL_HZ,
};

static i2c_master_bus_handle_t i2c_bus;
static i2c_master_dev_handle_t ir_sensor;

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

void esp_now_rx_cb(const esp_now_recv_info_t *esp_now_info, const uint8_t *data, int data_len){
    
    if(*data != 5 || *data != 11){
        printf("Face received");
    }else if(*data == 11){
        printf("PWM control received");
    }else{
        printf("Turn off received");
    }
}

void setup_i2c_master(void *pvParams){
    esp_err_t esp_ret;

    esp_ret = i2c_new_master_bus(&bus_cfg, &i2c_bus);
    if(esp_ret != ESP_OK){
        printf("Failed to initialzie I2C bus");
        abort();
    }

    esp_ret = i2c_master_bus_add_device(i2c_bus, &ir_cfg, &ir_sensor);
    if(esp_ret != ESP_OK){
        printf("Failed to initialzie APDS9960 sensor handler");
        abort();
    }

    esp_ret =apds_init();
    if(esp_ret != ESP_OK){
        printf("Failed to initialzie APDS9960 sensor");
        abort();
    }

    vTaskDelete(NULL);
}

void setup_wifi_soft_ap(){
    esp_err_t esp_ret;
    wifi_init_config_t wifi_config = WIFI_INIT_CONFIG_DEFAULT();

    esp_ret = esp_netif_init();
    if(esp_ret != ESP_OK){
        printf("Failed to initialize NETIF");
        abort();
    }
    esp_event_loop_create_default();

    esp_ret = esp_wifi_init(&wifi_config);
    if(esp_ret != ESP_OK){
        printf("Failed to initialize WiFi SoftAP");
        abort();
    }
    esp_ret = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_ret = esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    esp_ret = esp_wifi_set_channel(128, WIFI_SECOND_CHAN_NONE);

    esp_ret = esp_wifi_set_mode(WIFI_MODE_AP);
    if(esp_ret != ESP_OK){
        printf("Failed to set WiFi to SoftAP mode");
        abort();
    }

    esp_ret = esp_wifi_start();
    
    if(esp_ret != ESP_OK){
        switch (esp_ret)
        {
        case ESP_ERR_WIFI_NOT_INIT:
            printf("Failed to initialize WiFi Station due to lack of esp_wifi_init");
            break;
        case ESP_ERR_INVALID_ARG:
            printf("Failed to initialize WiFi Station due to invalid argument");
            break;
        case ESP_ERR_NO_MEM:
            printf("Failed to initialize WiFi Station due to lack of memory");
            break;
        case ESP_ERR_WIFI_CONN:
            printf("Failed to initialize WiFi Station due to wrong STA block");
            break;
        default:
            printf("Failed to initialize WiFi Station due to unknown block config");
            break;
        }
        abort();
    }
}

void setup_esp_now(void *pvParams){
    esp_err_t esp_ret;

    setup_wifi_soft_ap();

    esp_ret = esp_now_init();
    if(esp_ret != ESP_OK){
        printf("Failed to initalize ESP NOW");
        abort();
    }

    esp_ret = esp_now_register_recv_cb(esp_now_rx_cb);
    if(esp_ret != ESP_OK){
        printf("Failed to register ESP NOW RX callback");
        abort();
    }
    
    vTaskDelete(NULL);
}

void setup_pwm(void *pvParams){
    esp_err_t esp_ret;

    ledc_timer_config_t timer_cfg = {
        .clk_cfg = LEDC_USE_XTAL_CLK,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .freq_hz = 4000,
        .timer_num = LEDC_TIMER_0,
        .duty_resolution = LEDC_TIMER_4_BIT,
    };

    esp_ret = ledc_timer_config(&timer_cfg);
    if(esp_ret != ESP_OK){
        printf("Failed to initialize PWM timer");
        abort();
    }

    ledc_channel_config_t channel_cfg = {
        .channel = LEDC_CHANNEL_0,
        .duty = 4,
        .gpio_num = 9,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .timer_sel = LEDC_TIMER_0,
        .hpoint = 0
    };

    esp_ret = ledc_channel_config(&channel_cfg);
    if(esp_ret != ESP_OK){
        printf("Failed to initialize PWM channel");
        abort();
    }

    printf("Successful config");

    vTaskDelete(NULL);

}

void i2c_ir_test(void *pvParams){
    uint8_t proxy_data = 0u;
    while(1){
        apds_read(0x9c, &proxy_data);
        //printf("Data received: %d\n", proxy_data);
        ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, proxy_data / 16);
        ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
        vTaskDelay(200 / portTICK_PERIOD_MS);
    }
}

void app_main() {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK( nvs_flash_erase() );
        ret = nvs_flash_init();
    }

    xTaskCreate(
        setup_esp_now,
        "ESPNOW setup",
        MAX_STACK_SIZE,
        NULL,
        1,
        NULL
    );

    xTaskCreate(
        setup_pwm,
        "PWM setup",
        MAX_STACK_SIZE,
        NULL,
        1,
        NULL
    );

    xTaskCreate(
        setup_i2c_master,
        "Setup I2C Master",
        MAX_STACK_SIZE,
        NULL,
        1,
        NULL
    );

    xTaskCreate(
        i2c_ir_test,
        "I2C test",
        MAX_STACK_SIZE,
        NULL,
        1,
        NULL
    );
}