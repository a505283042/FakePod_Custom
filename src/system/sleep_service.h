#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

// 睡眠关机：无用户操作达到设定分钟数后，保存现场并进入 Deep-sleep（µA 级超低功耗），
// 由辅助键 K1(GPIO0) 快速点按唤醒；唤醒等价于一次冷启动，自动恢复音乐现场。
//
// 注意：K1(GPIO0) 是 strap 脚，唤醒时必须快速点按、不要长按——按住过久会在复位采样时
// 把 GPIO0 拉低，导致 ROM 进入串口下载模式（设备看似无响应，需电源键复位）。
// 电源键 K2(GPIO48) 不是 RTC GPIO，无法唤醒 Deep-sleep，故不作为睡眠唤醒键。
//
// 档位为运行时状态（不存 NVS）：0 = 关闭，其余取值 30/60/90/120 分钟。
// Deep-sleep 唤醒 / 复位后 RAM 丢失，定时自动失效（一次性）。
// 到点后即使正在播放音乐也会触发睡眠（不被播放状态抑制）；息屏/AOD/锁屏照常生效。

esp_err_t sleep_service_init(void);             // 开机调用：记录唤醒原因、启动计时
uint8_t   sleep_service_get_timer_minutes(void);// 当前定时档位（运行时）
bool      sleep_service_set_timer_minutes(uint8_t minutes); // 设置档位并重置计时；非法值返回 false
void      sleep_service_notify_user_activity(void); // K1/K2/触摸等用户活动时重置计时
void      sleep_service_update(void);           // 系统循环每轮调用：检查是否到点
void      sleep_service_reset_timer(void);      // 重置计时，避免刚启用就触发
