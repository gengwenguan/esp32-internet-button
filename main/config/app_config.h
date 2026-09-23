#ifndef APP_CONFIG_H
#define APP_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "servo.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_CONFIG_MQTT_URI_MAX_LEN     128
#define APP_CONFIG_MQTT_TOPIC_MAX_LEN   128

/* 最大舵机数 = 舵机通道上限（受 LEDC 通道与供电约束） */
#define APP_CONFIG_MAX_SERVOS           SERVO_MAX_CHANNELS
/* 每个舵机最多挂载的动作数（如 开/关、多档位） */
#define APP_CONFIG_MAX_ACTIONS          4

#define APP_CONFIG_SERVO_ANGLE_MIN      0
#define APP_CONFIG_SERVO_ANGLE_MAX      180
#define APP_CONFIG_SERVO_HOLD_MIN_MS    0
#define APP_CONFIG_SERVO_HOLD_MAX_MS    5000

/* 单个动作：把舵机转到 angle 保持 hold_ms 再回到舵机的 idle 角度，
 * 由 mqtt_topic 触发。多个动作共用所属舵机的 GPIO / LEDC 通道。 */
typedef struct {
    bool     enabled;
    uint16_t angle;         /* 该动作的目标角度（如开灯左转 30°，关灯右转 150°） */
    uint16_t hold_ms;       /* 到位后保持时长 */
    char     mqtt_topic[APP_CONFIG_MQTT_TOPIC_MAX_LEN]; /* 触发该动作的 topic */
} action_cfg_t;

/* 单个物理舵机：占一路 GPIO / LEDC 通道，有唯一静止角度，
 * 下面挂载多个动作（每个动作转到不同角度、各自 topic）。 */
typedef struct {
    bool         enabled;       /* 仅 enabled 的舵机会绑定通道并订阅其动作 topic */
    uint8_t      gpio;          /* PWM 输出引脚（须通过 servo_gpio_is_allowed 校验） */
    uint16_t     idle_angle;    /* 唯一静止（复位）角度 */
    uint8_t      action_count;  /* 已配置的动作数（1 ~ APP_CONFIG_MAX_ACTIONS） */
    action_cfg_t actions[APP_CONFIG_MAX_ACTIONS];
} servo_cfg_t;

typedef struct {
    /* MQTT 主路径配置：broker 全局共用，各动作用不同 topic 区分 */
    bool     mqtt_enabled;
    char     mqtt_broker_uri[APP_CONFIG_MQTT_URI_MAX_LEN];
    /* 舵机列表 */
    uint8_t     servo_count;
    servo_cfg_t servos[APP_CONFIG_MAX_SERVOS];
} app_config_t;

typedef struct {
    bool has_mqtt_enabled;
    bool mqtt_enabled;
    bool has_mqtt_broker_uri;
    char mqtt_broker_uri[APP_CONFIG_MQTT_URI_MAX_LEN];

    /* 舵机列表整体替换：has_servos=true 时用 servo_count/servos 覆盖全部 */
    bool        has_servos;
    uint8_t     servo_count;
    servo_cfg_t servos[APP_CONFIG_MAX_SERVOS];
} app_config_patch_t;

esp_err_t app_config_init(void);
void      app_config_get(app_config_t *out);
esp_err_t app_config_update(const app_config_patch_t *patch);

/**
 * @brief 按当前配置把舵机通道与硬件对齐（attach 启用项 / detach 其余）
 *
 * 对每个逻辑通道 i：若对应舵机存在且 enabled，则绑定其 GPIO 并归位到
 * idle 角度；否则解绑。启动时与 Web 修改舵机配置后调用即可让硬件生效。
 */
void      app_config_apply_servo(void);

#ifdef __cplusplus
}
#endif

#endif // APP_CONFIG_H
