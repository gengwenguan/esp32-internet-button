#ifndef SERVO_H
#define SERVO_H

#include "esp_err.h"

// 舵机 PWM 信号输出引脚（连接 SG90 的信号线 / 橙色线）。
//
// 调试技巧：测试 ntfy 链路 / 业务逻辑时，如果不希望真的触发实物按键
// 点击，可以把 GPIO 改成一个空闲、未连接舵机的引脚（例如 GPIO 2 自带
// 板载 LED，方便观察），重新烧录后舵机不会动作但代码路径仍然完整。
//   测试用：    #define SERVO_PWM_GPIO   2
//   生产部署：  #define SERVO_PWM_GPIO   13
#define SERVO_PWM_GPIO         13

// SG90 标定（不同舵机略有差异，必要时微调）
#define SERVO_MIN_PULSE_US     500     // 对应 0°
#define SERVO_MAX_PULSE_US     2500    // 对应 180°
#define SERVO_FREQ_HZ          50      // 周期 20ms

/**
 * @brief 初始化舵机 PWM（LEDC 50Hz）
 */
esp_err_t servo_init(void);

/**
 * @brief 设置舵机角度（0~180 度）
 */
esp_err_t servo_set_angle(int angle_deg);

/**
 * @brief 模拟一次按键点击：
 *  从 idle_angle 转到 press_angle 保持 hold_ms 后回到 idle_angle
 *
 * @param press_angle 按下角度（如 60）
 * @param idle_angle  抬起角度（如 90）
 * @param hold_ms     按下持续毫秒数（如 200）
 */
esp_err_t servo_click(int press_angle, int idle_angle, int hold_ms);

#endif // SERVO_H
