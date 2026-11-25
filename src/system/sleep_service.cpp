#include "sleep_service.h"

#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lvgl_port.h"

#include "board_pins.h"
#include "persistent_state.h"
#include "audio_service.h"
#include "wifi_service.h"
#include "ble_remote_service.h"
#include "usb_storage_service.h"
#include "display.h"

static const char *TAG = "sleep_svc";

static bool     g_ready = false;
static uint32_t g_last_activity_tick = 0;   // 最近一次用户活动的 tick
static bool     g_entering = false;         // 防止重入

// 运行时档位（不存 NVS）：Deep-sleep / 复位后 RAM 丢失，定时自动失效（一次性）。
static uint8_t  g_sleep_timer_minutes = 0U;

static uint32_t now_ms(void)
{
    return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

static bool sleep_timer_minutes_valid(uint8_t minutes)
{
    switch (minutes) {
        case 0U:
        case 30U:
        case 60U:
        case 90U:
        case 120U:
            return true;
        default:
            return false;
    }
}

uint8_t sleep_service_get_timer_minutes(void)
{
    return g_sleep_timer_minutes;
}

bool sleep_service_set_timer_minutes(uint8_t minutes)
{
    if (!sleep_timer_minutes_valid(minutes)) return false;
    g_sleep_timer_minutes = minutes;
    g_last_activity_tick = now_ms();  // 切换档位后重置计时，避免刚启用就触发
    return true;
}

esp_err_t sleep_service_init(void)
{
    g_last_activity_tick = now_ms();
    g_ready = true;
    g_entering = false;

    esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
    if (cause == ESP_SLEEP_WAKEUP_EXT1) {
        // 定时档位为运行时状态，冷启动（含 Deep-sleep 唤醒）后 g_sleep_timer_minutes 已为 0，
        // 天然失效，无需额外清理。
        ESP_LOGI(TAG, "开机：本次为 Deep-sleep 唤醒（辅助键 K1），按冷启动恢复现场");
    } else {
        ESP_LOGI(TAG, "开机：唤醒原因=%d（非睡眠唤醒）", (int)cause);
    }
    return ESP_OK;
}

void sleep_service_notify_user_activity(void)
{
    g_last_activity_tick = now_ms();
}

void sleep_service_reset_timer(void)
{
    g_last_activity_tick = now_ms();
}

// 入睡前收尾：停音频 → 关 Wi-Fi → 关 BLE → 关屏 → 保存现场。
// 全部为尽力而为：Deep-sleep 会硬切所有数字域与射频，这里主要是避免触发断言、
// 并让面板/无线有机会进入低功耗态。任一步超时都继续往下走到 deep sleep。
static void shutdown_before_sleep(void)
{
    // 1) 音频：等待 pop-free 安全停止
    audio_service_stop(true);

    // 2) Wi-Fi：异步停，轮询到释放射频或超时
    wifi_service_stop();
    const uint32_t wifi_deadline = now_ms() + 3000U;
    while (wifi_service_owns_radio() && (now_ms() < wifi_deadline)) {
        wifi_service_update();
        vTaskDelay(pdMS_TO_TICKS(80));
    }

    // 3) BLE：先请求关闭，再泵 update() 等到栈真正下电或超时
    //    （放在 Wi-Fi 之后，避免 wifi_service_stop 清理后把 BLE 又恢复起来）
    ble_remote_service_set_mode(DeviceBluetoothMode::Off);
    const uint32_t ble_deadline = now_ms() + 3000U;
    BleRemoteSnapshot ble;
    while (now_ms() < ble_deadline) {
        ble_remote_service_update();
        if (ble_remote_service_get_snapshot(&ble) && !ble.stack_initialized) break;
        vTaskDelay(pdMS_TO_TICKS(80));
    }

    // 4) 显示：让 CO5300 面板进入休眠（SLPIN），否则亮屏会吃掉省电收益。
    //    尽量拿 LVGL 锁避免与刷新任务抢 SPI；拿不到也直接下发（马上要重启）。
    if (lvgl_port_lock(300)) {
        display_set_output_enabled(false);
        lvgl_port_unlock();
    } else {
        display_set_output_enabled(false);
    }

    // 5) 保存现场（音量 / 循环模式 / 选曲来源），唤醒冷启动时由 boot_state 恢复
    persistent_state_flush();
}

static void enter_deep_sleep(void)
{
    if (g_entering) return;
    g_entering = true;

    ESP_LOGW(TAG, "触发睡眠关机：进入 Deep-sleep，按辅助键 K1 快速点按唤醒");

    shutdown_before_sleep();

    // 配置唤醒源：仅 K1(GPIO0)，低电平有效。
    // GPIO0 有外部 10k 上拉，Deep-sleep 期间保持高电平；按下 K1 拉低即触发 ext1 唤醒。
    gpio_pullup_en((gpio_num_t)FAKEPOD_AUX_KEY);
    esp_err_t ret = esp_sleep_enable_ext1_wakeup_io(
        1ULL << FAKEPOD_AUX_KEY, ESP_EXT1_WAKEUP_ANY_LOW);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "配置 ext1 唤醒失败(%s)，放弃本次睡眠以免设备睡死", esp_err_to_name(ret));
        g_entering = false;
        g_last_activity_tick = now_ms();   // 稍后重试
        return;
    }

    esp_deep_sleep_start();

    // 正常不应返回；返回说明异常，重置状态避免立刻再次触发
    ESP_LOGE(TAG, "esp_deep_sleep_start 意外返回");
    g_entering = false;
    g_last_activity_tick = now_ms();
}

void sleep_service_update(void)
{
    if (!g_ready || g_entering) return;

    const uint8_t minutes = g_sleep_timer_minutes;
    if (minutes == 0U) return;  // 关闭（运行时状态，Deep-sleep / 复位后自动为 0）

    // TF 卡被电脑挂载时不睡眠，避免打断文件读写
    if (usb_storage_service_is_active() && usb_storage_service_blocks_normal_runtime()) {
        return;
    }

    const uint32_t idle_ms = now_ms() - g_last_activity_tick;
    const uint32_t threshold_ms = (uint32_t)minutes * 60U * 1000U;
    if (idle_ms >= threshold_ms) {
        enter_deep_sleep();
    }
}
