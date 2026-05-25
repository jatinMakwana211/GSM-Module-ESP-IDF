#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "driver/uart.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"

#define UART_NUM UART_NUM_1
#define TXD_PIN 17
#define RXD_PIN 18
#define BUF_SIZE 1024

// --------- RELAY PINS ----------
#define RELAY1_GPIO 14   // Pump Relay
#define RELAY2_GPIO 21 
// -------------------------------

// --------- FLOW SENSOR ----------
#define FLOW_SENSOR_GPIO GPIO_NUM_13
// -------------------------------

// --------- ADMIN NUMBER --------
#define ADMIN_NUMBER "+918128416007"
// -------------------------------

static const char *TAG = "A7672S";

// -------- FLOW VARIABLES --------
float max_flow_rate = 0.0;
char flow_result_number[20] = {0};

volatile uint32_t pulse_count = 0;
float flow_rate = 0.0;
int flow_check_active = 0;
int flow_check_timer_sec = 0;
int flow_detection_time = 20;   // 🔥 DEFAULT = 10 sec (Dynamic via GSM)

// -------- SECURITY VARIABLES --------
static int pin_verified = 0;
static int wrong_pin_sent = 0;
static char last_sender_number[20] = {0};
static char current_pin[10] = "0211";

// -------- ADMIN TIME CHANGE SECURITY --------
int waiting_for_time_password = 0;
int requested_new_time = 0;
char time_request_number[20] = {0};

// -------- FLOW SENSOR ISR --------
static void IRAM_ATTR flow_pulse_isr(void *arg)
{
    pulse_count++;
}

// -------- RELAY FUNCTIONS --------
void relay_init()
{
    gpio_reset_pin(RELAY1_GPIO);
    gpio_set_direction(RELAY1_GPIO, GPIO_MODE_OUTPUT);

    gpio_reset_pin(RELAY2_GPIO);
    gpio_set_direction(RELAY2_GPIO, GPIO_MODE_OUTPUT);

    gpio_set_level(RELAY1_GPIO, 1);
    gpio_set_level(RELAY2_GPIO, 1);
}

void relay1_on()  { 
    ESP_LOGI(TAG, "Pump ON");  
    gpio_set_level(RELAY1_GPIO, 0); 
}
void relay1_off() { 
    ESP_LOGI(TAG, "Pump OFF"); 
    gpio_set_level(RELAY1_GPIO, 1); 
}
void relay2_on()  { 
    gpio_set_level(RELAY2_GPIO, 0); 
}
void relay2_off() { 
    gpio_set_level(RELAY2_GPIO, 1); 
}


void start_pump_pulse()
{
    gpio_set_level(RELAY1_GPIO, 0);   // relay ON
    vTaskDelay(pdMS_TO_TICKS(1300));   // press button for 0.8 sec
    gpio_set_level(RELAY1_GPIO, 1);   // relay OFF
}

void stop_pump_pulse()
{
    gpio_set_level(RELAY2_GPIO, 0);   // relay ON
    vTaskDelay(pdMS_TO_TICKS(1300));
    gpio_set_level(RELAY2_GPIO, 1);   // relay OFF
}

// -------- UART INIT --------
void uart_init()
{
    uart_config_t uart_config = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE
    };

    uart_driver_install(UART_NUM, BUF_SIZE * 2, 0, 0, NULL, 0);
    uart_param_config(UART_NUM, &uart_config);
    uart_set_pin(UART_NUM, TXD_PIN, RXD_PIN, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
}

// -------- GSM FUNCTIONS --------
void send_at_command(const char *cmd)
{
    uart_write_bytes(UART_NUM, cmd, strlen(cmd));
    uart_write_bytes(UART_NUM, "\r\n", 2);
    vTaskDelay(pdMS_TO_TICKS(500));
}

void send_sms(const char *number, const char *message)
{
    char cmd[64];
    snprintf(cmd, sizeof(cmd), "AT+CMGS=\"%s\"", number);
    send_at_command(cmd);

    vTaskDelay(pdMS_TO_TICKS(500));
    uart_write_bytes(UART_NUM, message, strlen(message));
    uart_write_bytes(UART_NUM, "\x1A", 1);

    ESP_LOGI(TAG, "SMS Sent to %s: %s", number, message);
    vTaskDelay(pdMS_TO_TICKS(2000));
}

void gsm_init()
{
    send_at_command("AT");
    send_at_command("ATE0");
    send_at_command("AT+CMGF=1");
    send_at_command("AT+CNMI=1,2,0,0,0");
}

void extract_sender_number(char *data)
{
    char *start = strstr(data, "+CMT: \"");
    if (!start) return;

    start += 7;
    char *end = strchr(start, '"');
    if (!end) return;

    int len = end - start;
    if (len <= 0 || len >= (int)sizeof(last_sender_number)) return;

    strncpy(last_sender_number, start, len);
    last_sender_number[len] = '\0';

    ESP_LOGI(TAG, "Sender Number: %s", last_sender_number);
}

// -------- FLOW MONITOR TASK (DYNAMIC TIME) --------
void flow_monitor_task(void *arg)
{
    while (1)
    {
        if (flow_check_active)
        {
            uint32_t pulses = pulse_count;
            pulse_count = 0;

            flow_rate = pulses / 7.5;

            if (flow_rate > max_flow_rate)
                max_flow_rate = flow_rate;

            ESP_LOGI("FLOW", "Flow: %.2f L/min | Max: %.2f | Time: %d/%d sec",
                     flow_rate, max_flow_rate,
                     flow_check_timer_sec, flow_detection_time);

            flow_check_timer_sec++;

            // 🔥 NOW USING DYNAMIC TIME (NOT FIXED 10)
            if (flow_check_timer_sec >= flow_detection_time)
            {
                ESP_LOGI("FLOW", "Flow Check Completed (%d sec)", flow_detection_time);

                if (strlen(flow_result_number) > 0)
                {
                    char sms_msg[120];

                    if (max_flow_rate > 0.5)
                    {
                        snprintf(sms_msg, sizeof(sms_msg),
                                 "Water pump starting successfully | Max Flow: %.2f L/min",
                                 max_flow_rate);
                    }
                    else
                    {
                        snprintf(sms_msg, sizeof(sms_msg),
                                 "Water pump starting FAIL | No water flow | Max Flow: %.2f L/min",
                                 max_flow_rate);
                    }

                    send_sms(flow_result_number, sms_msg);
                }

                flow_check_active = 0;
                flow_check_timer_sec = 0;
                max_flow_rate = 0.0;
                pulse_count = 0;
            }
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

// -------- UART TASK --------
void uart_task(void *arg)
{
    uint8_t *data = (uint8_t *)malloc(BUF_SIZE);
    if (!data) vTaskDelete(NULL);

    // Time change state machine
    static int waiting_for_time_password = 0;
    static int pending_new_time = 0;
    static char time_change_number[20] = {0};

    while (1)
    {
        int len = uart_read_bytes(UART_NUM, data, BUF_SIZE - 1, pdMS_TO_TICKS(1000));

        if (len > 0)
        {
            data[len] = '\0';
            ESP_LOGI(TAG, "Received: %s", (char *)data);

            // Ignore modem responses & service SMS headers
            if (strstr((char *)data, "+CMGS") ||
                strstr((char *)data, "OK") ||
                strstr((char *)data, ">"))
            {
                continue;
            }

            extract_sender_number((char *)data);

            // ================= ADMIN: DIRECT PASSWORD CHANGE =================
            // Command: Jatin**1234  (NO old password required)
            if (strstr((char *)data, "Jatin**") &&
                !strstr((char *)data, "JatinTime**"))
            {
                if (strcmp(last_sender_number, ADMIN_NUMBER) != 0)
                {
                    send_sms(last_sender_number, "Unauthorized: Admin Only");
                    continue;
                }

                char *ptr = strstr((char *)data, "Jatin**") + 7;

                if (strlen(ptr) >= 4)
                {
                    strncpy(current_pin, ptr, 4);
                    current_pin[4] = '\0';

                    ESP_LOGI(TAG, "Admin changed password to: %s", current_pin);
                    send_sms(last_sender_number, "Password Updated Successfully");

                    // Reset verification for security
                    pin_verified = 0;
                    wrong_pin_sent = 0;
                }
                else
                {
                    send_sms(last_sender_number, "Invalid Password Format (Use 4 digits)");
                }
                continue;
            }

            // ================= ADMIN: REQUEST FLOW TIME CHANGE =================
            // Command: JatinTime**15
            if (strstr((char *)data, "JatinTime**"))
            {
                if (strcmp(last_sender_number, ADMIN_NUMBER) != 0)
                {
                    send_sms(last_sender_number, "Unauthorized: Admin Only");
                    continue;
                }

                char *ptr = strstr((char *)data, "JatinTime**") + 11;
                int new_time = atoi(ptr);

                if (new_time < 1 || new_time > 120)
                {
                    send_sms(last_sender_number, "Invalid Time! Use 1-120 sec");
                    continue;
                }

                // Ask for password confirmation
                waiting_for_time_password = 1;
                pending_new_time = new_time;

                strncpy(time_change_number, last_sender_number,
                        sizeof(time_change_number) - 1);
                time_change_number[sizeof(time_change_number) - 1] = '\0';

                send_sms(last_sender_number,
                         "Enter Password to Confirm Time Change");

                ESP_LOGI(TAG,
                         "Waiting for password to update flow time: %d sec",
                         pending_new_time);
                continue;
            }

            // ================= PASSWORD CONFIRMATION FOR TIME CHANGE =================
            if (waiting_for_time_password &&
                strstr((char *)data, current_pin) &&
                strcmp(last_sender_number, time_change_number) == 0)
            {
                flow_detection_time = pending_new_time;
                waiting_for_time_password = 0;

                char reply[80];
                snprintf(reply, sizeof(reply),
                         "Flow detection time updated to %d sec",
                         flow_detection_time);

                send_sms(last_sender_number, reply);
                ESP_LOGI(TAG, "Flow detection time confirmed: %d sec",
                         flow_detection_time);
                continue;
            }

            // Wrong password during time change
            if (waiting_for_time_password &&
                strcmp(last_sender_number, time_change_number) == 0)
            {
                send_sms(last_sender_number,
                         "Wrong Password! Time Change Cancelled");
                waiting_for_time_password = 0;
                ESP_LOGW(TAG, "Wrong password for time change");
                continue;
            }

            // ================= NORMAL PIN VERIFICATION (FOR ALL USERS) =================
            if (strlen(last_sender_number) > 0 &&
                strstr((char *)data, current_pin))
            {
                pin_verified = 1;
                wrong_pin_sent = 0;
                send_sms(last_sender_number, "PIN Successfully Verified");
                continue;
            }

            // ================= BLOCK COMMANDS IF PIN NOT VERIFIED =================
            if (!pin_verified)
            {
                if (!wrong_pin_sent && strlen(last_sender_number) > 0)
                {
                    send_sms(last_sender_number,
                             "Enter Correct Password First");
                    wrong_pin_sent = 1;
                }
                ESP_LOGW(TAG, "PIN Not Verified - Command Blocked");
                continue;
            }

            // ================= LEDON (PUMP START + FLOW CHECK) =================
            if (strstr((char *)data, "LEDON"))
            {
                ESP_LOGI(TAG, "Command: LEDON -> Pump ON + Flow Verification");

                // relay1_on();
                // relay2_off();
                start_pump_pulse();
                strncpy(flow_result_number, last_sender_number,
                        sizeof(flow_result_number) - 1);
                flow_result_number[sizeof(flow_result_number) - 1] = '\0';

                flow_check_active = 1;
                flow_check_timer_sec = 0;
                pulse_count = 0;
                max_flow_rate = 0.0;

                char msg[80];
                snprintf(msg, sizeof(msg),
                         "Pump ON - Checking Water Flow (%d sec)",
                         flow_detection_time);

                send_sms(last_sender_number, msg);
            }
            // ================= LEDOFF =================
            else if (strstr((char *)data, "LEDOFF"))
            {
                ESP_LOGI(TAG, "Command: LEDOFF -> Pump OFF");

                // relay1_off();
                // relay2_on();

                stop_pump_pulse();
                
                flow_check_active = 0;

                send_sms(last_sender_number, "Pump OFF");
            }
        }
    }

    free(data);
}

// -------- MAIN --------
void app_main(void)
{
    uart_init();
    relay_init();

    gpio_config_t flow_io = {
        .pin_bit_mask = (1ULL << FLOW_SENSOR_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_POSEDGE
    };
    gpio_config(&flow_io);

    gpio_install_isr_service(0);
    gpio_isr_handler_add(FLOW_SENSOR_GPIO, flow_pulse_isr, NULL);

    vTaskDelay(pdMS_TO_TICKS(2000));

    ESP_LOGI(TAG, "Initializing GSM Module...");
    gsm_init();

    xTaskCreate(uart_task, "uart_task", 4096, NULL, 5, NULL);
    xTaskCreate(flow_monitor_task, "flow_monitor_task", 4096, NULL, 5, NULL);

    ESP_LOGI(TAG, "System Ready: GSM + Pump + Dynamic Flow Time");
}