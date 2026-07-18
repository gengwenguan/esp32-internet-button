| Supported Targets | ESP32 | ESP32-C2 | ESP32-C3 | ESP32-C5 | ESP32-C6 | ESP32-C61 | ESP32-H2 | ESP32-H21 | ESP32-H4 | ESP32-P4 | ESP32-S2 | ESP32-S3 |
| ----------------- | ----- | -------- | -------- | -------- | -------- | --------- | -------- | --------- | -------- | -------- | -------- | -------- |

# ESP32 Internet Button（互联网按键）

基于 ESP-IDF 的物联网"远程按键"固件：通过 MQTT 接收触发消息，驱动舵机模拟物理按键点击。支持 SoftAP + Captive Portal 网页配网、内置 Web 配置页。采用**「舵机 + 多动作」两层模型**：每个物理舵机占一路 GPIO 通道、有唯一静止角度，其下可挂载多个动作，每个动作转到不同角度并由独立 MQTT topic 触发——因此一个舵机即可实现"左转开灯、右转关灯"这类多功能场景。

## 功能特性

- **网页配网**：首次上电进入 `APSTA` 模式，开放热点 `ESP32-Button-Prov`，配合 Captive Portal 自动弹出配网页，填写目标 WiFi 即可联网；连上后自动关闭热点切回 STA。失联会自动重启热点便于重新配网（重连集中节流，配网期间让出射频保证配网页稳定）。
- **舵机 + 多动作模型**：每个**舵机**有 GPIO、唯一静止角度（idle）；其下挂载多个**动作**，每个动作有目标角度、保持时长、独立 MQTT topic。触发某动作 = 转到该角度保持 hold_ms 再回到舵机的静止角度。
- **MQTT 触发**：连接可配置的 MQTT broker，为每个启用动作以 QoS 1 订阅其 topic，收到消息按 topic 路由到对应 (舵机, 动作)。仅过滤 MQTT 明确标记的重复投递，不使用会误杀正常动作的时间窗去重；broker / topic 变化由后台 supervisor 自动重连、重新订阅。
- **数量上限（芯片自适应）**：舵机数 = `min(8, SOC_LEDC_CHANNEL_NUM)`（ESP32/S2/S3 为 8，C3/C6/H2 为 6），每舵机最多 4 个动作。换芯片只需 `idf.py set-target` 重新编译，无需改代码。
- **舵机控制**：基于 LEDC，50Hz PWM，SG90 标定（500µs→0°，2500µs→180°），所有通道共享一个定时器、各自绑定 GPIO。
- **GPIO 芯片自适应校验**：用 `GPIO_IS_VALID_OUTPUT_GPIO()` 按当前芯片判定有效输出引脚，叠加排除 Flash/PSRAM 占用引脚；strapping（启动敏感）引脚不禁用但在 Web 下拉项标注 ⚠️ 警告。
- **异步动作执行**：MQTT/HTTP 回调只把动作提交到每个物理舵机的独立队列，同一舵机串行执行，不同舵机互不阻塞，网络任务不会等待舵机转动。
- **Web 配置页**：内置紧凑型单页 UI，可在线增删舵机与动作，配置 GPIO、角度和 topic。前端会拦截重复 GPIO/Topic、越界数值和未保存配置测试；状态区展示网络信息及 MQTT 等待网络/连接/订阅/就绪/错误状态。
- **Web 开发日志**：页面底部提供可折叠日志面板；仅展开时按游标增量获取日志，折叠后立即停止请求。设备端使用固定容量环形缓冲区，不会随运行时间增长。
- **配置持久化**：所有配置通过 NVS（舵机列表以 blob 形式）保存，掉电不丢失，加载时做完整校验，非法配置回退默认值。

## 启动流程

`app_main()`（见 `main/main.c`）依次执行：

1. 初始化 NVS。
2. `app_config_init()` 加载持久化配置。
3. `servo_init()` 初始化舵机子系统，并按当前舵机配置绑定/归位各通道。
4. `wifi_prov_init()` 启动网络栈、SoftAP+STA 配网与 Web 服务。
5. `mqtt_listener_start()` 启动 MQTT 监听任务。

## 模块结构

```
main/
├── main.c                  应用入口与启动编排
├── config/app_config.*     配置管理（NVS 持久化、校验、舵机对齐）
├── network/wifi_prov.*     WiFi 配网（SoftAP+STA / Captive Portal）
├── network/dns_server.*    Captive Portal 用的 DNS 服务器
├── web/web_server.*        HTTP 服务器与 REST API
├── web/pages.h             内置 HTML 页面
├── servo/servo.*           舵机（LEDC PWM）控制与 GPIO 校验
└── mqtt/mqtt_listener.*    MQTT 订阅监听与动作路由
```

## HTTP 接口

| 方法 | 路径 | 说明 |
| ---- | ---- | ---- |
| GET  | `/`            | 返回配置/控制网页 |
| POST | `/connect`     | 提交 WiFi 配网凭据（form: `ssid`、`password`） |
| GET  | `/api/status`  | 设备状态 JSON（网络信息、MQTT 连接/订阅状态、topic 数量、max_servos/max_actions 等） |
| GET  | `/api/config`  | 当前配置 JSON（含舵机数组，每舵机嵌套动作数组，及当前芯片可用 GPIO 列表） |
| POST | `/api/config`  | 更新配置（form-urlencoded，舵机列表整组替换；字段 `sv{i}_*` 与 `sv{i}_a{j}_*`） |
| POST | `/api/click?sv=I&act=J` | 立即触发舵机 I 的动作 J 一次（缺省 `sv=0&act=0`） |
| GET  | `/api/logs?since=N` | 获取序号 N 之后的增量开发日志（Web 日志面板展开时调用） |

## 硬件连接

- 舵机信号线接所配置的 GPIO（默认引脚见 Web 配置页 / `app_config` 默认值）。
- 舵机建议外部 5V 供电，与 ESP32 共地；多舵机请注意供电电流。
- ESP32 GPIO 输出为 3.3V 逻辑电平，SG90 等舵机通常可正常识别。

## 编译与烧录

```bash
idf.py set-target esp32         # 或其它受支持目标
idf.py build
idf.py -p PORT flash monitor
```

## 使用步骤

1. 烧录后上电，用手机/电脑连接开放热点 `ESP32-Button-Prov`。
2. 系统弹出 Captive Portal（或浏览器访问 `192.168.4.1`），填写目标 WiFi 并提交。
3. 设备联网后通过路由器分配的 IP 访问配置页，配置 MQTT broker，并为每个舵机设置 GPIO、静止角度，再为其下各动作配置目标角度、保持时长与 topic。
4. 向某动作的 topic 发布任意消息即可触发该舵机转到对应角度；也可在网页用"测试"按钮直接验证单个动作。

## Troubleshooting

* 上传失败：运行 `idf.py -p PORT monitor` 并复位开发板查看日志；必要时在 `menuconfig` 中降低下载波特率重试。

## 技术支持与反馈

* 技术问题：[esp32.com](https://esp32.com/) 论坛
* 功能请求或 Bug：在本仓库提交 issue
