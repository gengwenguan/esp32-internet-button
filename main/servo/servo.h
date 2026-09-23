#ifndef SERVO_H
#define SERVO_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "soc/soc_caps.h"

#ifdef __cplusplus
extern "C" {
#endif

// 期望支持的最大舵机（模拟按钮）数量上限。
#define SERVO_DESIRED_MAX_CHANNELS   4

// 实际支持数量 = min(期望上限, 当前芯片 LEDC 通道数)。
// 每路舵机占用一个 LEDC channel；按芯片自适应封顶，避免在通道不足的
// 芯片上配置失败。
#if SOC_LEDC_CHANNEL_NUM < SERVO_DESIRED_MAX_CHANNELS
#define SERVO_MAX_CHANNELS     SOC_LEDC_CHANNEL_NUM
#else
#define SERVO_MAX_CHANNELS     SERVO_DESIRED_MAX_CHANNELS
#endif

// SG90 标定（不同舵机略有差异，必要时微调）
#define SERVO_MIN_PULSE_US     500     // 对应 0°
#define SERVO_MAX_PULSE_US     2500    // 对应 180°
#define SERVO_FREQ_HZ          50      // 周期 20ms

/**
 * @brief 初始化舵机子系统（配置共享的 LEDC 50Hz timer）
 *
 * 仅初始化定时器，不绑定任何 GPIO 通道。具体通道由 servo_attach()
 * 按 Web 配置动态绑定。
 */
esp_err_t servo_init(void);

/**
 * @brief 在指定逻辑通道上绑定一个 GPIO 输出（幂等）
 *
 * @param ch    逻辑通道索引（0 ~ SERVO_MAX_CHANNELS-1）
 * @param gpio  PWM 输出引脚
 *
 * 若该通道已绑定到相同 GPIO 则直接返回成功；绑定到不同 GPIO 则重绑。
 */
esp_err_t servo_attach(int ch, int gpio);

/**
 * @brief 解绑指定逻辑通道（停止 PWM 输出）
 */
esp_err_t servo_detach(int ch);

/**
 * @brief 设置指定通道舵机角度（0~180 度）
 */
esp_err_t servo_set_angle(int ch, int angle_deg);

/**
 * @brief 模拟一次按键点击：
 *  从 idle_angle 转到 press_angle 保持 hold_ms 后回到 idle_angle
 *
 * @param ch          逻辑通道索引
 * @param press_angle 按下角度（如 60）
 * @param idle_angle  抬起角度（如 90）
 * @param hold_ms     按下持续毫秒数（如 200）
 */
esp_err_t servo_click(int ch, int press_angle, int idle_angle, int hold_ms);

/**
 * @brief 将一次点击提交到指定舵机的异步队列
 *
 * 每个物理舵机有独立 worker，同一舵机的动作按顺序执行，不同舵机可并行。
 * 本函数不等待舵机动作完成，适合 MQTT / HTTP 等网络事件回调。
 *
 * @return ESP_OK 提交成功；ESP_ERR_TIMEOUT 队列已满；其它值表示通道不可用
 */
esp_err_t servo_click_async(int ch, int press_angle, int idle_angle, int hold_ms);

/**
 * @brief 判断指定 GPIO 是否可安全用作舵机 PWM 输出
 *
 * 基于 ESP-IDF 的 GPIO_IS_VALID_OUTPUT_GPIO()（按当前编译的芯片型号自适应），
 * 再叠加排除 SPI Flash / PSRAM 占用引脚。strapping 引脚不在此屏蔽，
 * 仅由 servo_gpio_is_strapping() 提示警告。
 */
bool servo_gpio_is_allowed(int gpio);

/**
 * @brief 判断指定 GPIO 是否为 strapping（启动电平敏感）引脚
 *
 * 这类引脚物理上可输出 PWM，但上电瞬间电平会影响芯片启动模式，
 * 接舵机有抖动风险。Web 端据此给出警告而非硬性禁止。
 */
bool servo_gpio_is_strapping(int gpio);

/**
 * @brief 返回当前芯片的 GPIO 编号上限（SOC_GPIO_PIN_COUNT）
 *
 * 供上层（如 Web）遍历 0~count-1 枚举可用引脚。
 */
int servo_gpio_pin_count(void);

#ifdef __cplusplus
}
#endif

#endif // SERVO_H
