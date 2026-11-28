# AUTO 模式的运行时 IO 配置

`T_DISPLAY_SF32_AUTO` 下，由应用检测版型后调用 `*_init_with_pins()`，传入该版型的 IO。
这些接口只在 AUTO 模式声明和编译，不会使用 Kconfig 中的引脚默认值。
Keyboard、Joypad 固定模式继续调用原有初始化接口，使用 SDK Kconfig 引脚配置。
I2C 地址、I2C/UART 设备名及总线物理引脚仍由 SDK 配置。

## 引脚编号与接口

MCU 引脚使用 RT-Thread 引脚编号，例如 PA10 为 `10`，PA11 为 `11`。
XL9555 使用线性索引 `0..15`：P00 为 `0`，P07 为 `7`，P13 为 `11`，P14 为 `12`。
可选引脚传 `-1` 表示未连接；TCA8418 的中断脚必须有效。

| AUTO 初始化接口                                                      | 参数含义                                                              |
| -------------------------------------------------------------------- | --------------------------------------------------------------------- |
| `xl9555_init_with_pins(irq_pin, power_pin)`                          | MCU 中断脚；当前版型的 XL9555 外设电源使能脚                          |
| `ads1115_init_with_pins(int_pin)`                                    | MCU ALERT/RDY 中断脚；`-1` 使用轮询                                   |
| `key_board_tca8418_init_with_pins(irq_pin, reset_pin)`               | MCU 中断脚；XL9555 键盘复位脚                                         |
| `aw21009_app_init_with_pins(enable_pin)`                             | XL9555 LED 使能脚，保留原接口的启动灯光检查                           |
| `aw86224_init_with_pins(reset_pin, power_pin)`                       | XL9555 电机复位脚；板载共享外设电源使能脚                             |
| `uart_mux_init_with_pins(uart_name, select_pin)`                     | UART 设备名；XL9555 分流选择脚；`-1` 为 ESP32-C6 直连                 |
| `uart_mux_init_with_polarity(uart_name, select_pin, esp32c6_level)` | 额外配置选择 ESP32-C6 的电平（0 或 1）；GPS 使用相反电平 |
| `at_async_init_with_pins(uart_name, baudrate, reset_pin, on_xl9555)` | ESP32-C6 复位脚；`RT_TRUE` 表示 XL9555 索引，`RT_FALSE` 表示 MCU 引脚 |
| `l76k_init_with_pins(uart_name, baudrate, enable_pin, reset_pin)`    | UART 名称/波特率；XL9555 GPS 使能脚和复位脚                           |

初始化顺序为 XL9555 → UART 分流器 → GPS/ESP，或 XL9555 → 输入/LED/电机。
每个函数的返回值都需要检查；初始化失败后不要继续启动依赖它的外设。

AUTO 模式首次初始化必须通过带引脚接口完成，否则旧接口返回 `-RT_EINVAL`。
成功配置后的旧接口继续使用保存的引脚，供 RT-Thread 设备适配层和休眠恢复调用。
反初始化不会清除引脚配置。已初始化的设备拒绝更换引脚，返回 `-RT_EBUSY`；需要更换时先反初始化。
TCA8418 没有公开反初始化接口，应在启动扫描线程前确定引脚。
ESP AT 驱动运行时重复初始化仍返回 `-RT_EBUSY`。

## 当前 Keyboard 版型

启用对应驱动后，在应用已识别为 Keyboard 的分支调用以下接口：

```c
#include "xl9555.h"
#include "tca8418.h"
#include "aw21009.h"
#include "aw86224.h"
#include "uart_mux.h"
#include "esp32c6_at_uart.h"
#include "l76k.h"

#ifdef T_DISPLAY_SF32_AUTO
int keyboard_hw_init(void)
{
    int result;

    result = xl9555_init_with_pins(-1, 2); /* P02: 外设供电 */
    if (result != RT_EOK)
        return result;
    result = key_board_tca8418_init_with_pins(11, 7); /* PA11 / P07 */
    if (result != RT_EOK)
        return result;
    result = aw21009_app_init_with_pins(1); /* P01 */
    if (result != RT_EOK)
        return result;
    result = aw86224_init_with_pins(3, 2); /* P03 / P02 */
    if (result != RT_EOK)
        return result;
    result = uart_mux_init_with_polarity("uart2", 6, 1); /* P06: high = ESP */
    if (result != RT_EOK)
        return result;
    result = l76k_init_with_pins("uart2", 115200, 0, 4); /* P00 / P04 */
    if (result != RT_EOK)
        return result;
    return at_async_init_with_pins("uart2", 115200, 5, RT_TRUE); /* P05 */
}
#endif
```

当前 Keyboard 实测分流电平为 `0 = L76K`，`1 = ESP32-C6`，与原固定模式一致。
原引脚表中的电平描述与实测相反。不同版型可使用 `uart_mux_init_with_polarity()`
单独配置选择电平；`uart_mux_init_with_pins()` 默认 ESP32-C6 为高电平。
固定模式保留原有分流逻辑。
PA10 的 GPS PPS 未被当前 L76K 驱动使用，因此此接口没有 PPS 参数。

## 当前 Joypad 版型

```c
#include "xl9555.h"
#include "ads1115.h"
#include "aw86224.h"
#include "uart_mux.h"
#include "esp32c6_at_uart.h"

#ifdef T_DISPLAY_SF32_AUTO
int joypad_hw_init(void)
{
    int result;

    result = xl9555_init_with_pins(10, 12); /* PA10 / P14（索引 12） */
    if (result != RT_EOK)
        return result;
    result = ads1115_init_with_pins(11); /* PA11 */
    if (result != RT_EOK)
        return result;
    result = aw86224_init_with_pins(11, 12); /* P13 / P14 */
    if (result != RT_EOK)
        return result;
    result = uart_mux_init_with_pins("uart2", -1); /* 无分流器 */
    if (result != RT_EOK)
        return result;
    return at_async_init_with_pins("uart2", 115200, -1, RT_FALSE);
}
#endif
```

Joypad 给定的引脚表中没有 ESP32-C6 复位脚，因此传 `-1`；P00..P06 保留为按键输入。
无选择脚时，AUTO UART 后端拒绝切换到 GPS，返回 `-RT_ENOSYS`。

这两种版型的 I2C1 均为 PA37/PA38，UART2 均为 PA39 RX / PA40 TX，继续由 SDK 总线驱动配置。
PA36 的红外/WS2812 不属于上述七个驱动的引脚初始化接口。

## 与 RT-Thread 设备接口配合

先调用对应的 `*_init_with_pins()`，成功后再 `rt_device_open()` / `rt_adc_enable()`。
自动注册设备节点不会为 AUTO 模式选择具体版型或引脚。
检测和配置应由应用的单一初始化流程完成，开始读写或启动设备线程后不要并发修改配置。
如果检测前需要先访问 XL9555，可显式调用 `xl9555_init_with_pins(-1, -1)`，此时不配置中断或供电输出；
确定版型后先 `xl9555_deinit()`，再传入最终引脚重新初始化，并在此之后启动其他外设。
