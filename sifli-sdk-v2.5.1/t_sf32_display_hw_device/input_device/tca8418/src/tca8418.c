/**
 * @file tca8418.c
 * @brief TCA8418 driver implementation
 * @details This file contains the implementation of the TCA8418 driver,
 *          supporting key status and configuration.
 * @author Lq
 * @version 1.0
 * @date 2025-11-08
 */

#include "tca8418.h"
#include "rtconfig.h"
#include "rthw.h"
#include "ulog.h"
#include <string.h>
#include "xl9555.h"

static struct rt_i2c_bus_device *tca8418_i2c_bus = NULL;
static rt_sem_t key_sem;
static rt_mq_t key_mq = NULL;
static rt_bool_t tca8418_initialized = RT_FALSE;
#ifdef T_DISPLAY_SF32_AUTO
static rt_bool_t pins_configured;
static int tca8418_irq_pin = -1;
static int tca8418_reset_pin = -1;
#else
#define tca8418_irq_pin TCA8418_IRQ_PIN
#define tca8418_reset_pin TCA8418_RESET_PIN
#endif

static volatile bool tca8418_report_releases;

void key_board_set_report_releases(bool enabled)
{
    tca8418_report_releases = enabled;
}

static inline rt_err_t TCA8418_KPConfig(void);
static inline rt_err_t TCA8418_EnableInterrupt(void);
static void tca8418_int_isr(void *args);
static void tca8418_enable_irq_and_rescan(void);

#define TCA8418_KEY_EVENT_MAX       10
#define TCA8418_EVENT_COUNT_MASK    0x0F

#ifdef PKG_USING_TCA8418

static void tac8418_reset(void)
{
    if (tca8418_reset_pin < 0)
        return;
    xl9555_pin_mode((rt_uint8_t)tca8418_reset_pin, XL9555_PIN_OUTPUT);
    xl9555_digital_write((rt_uint8_t)tca8418_reset_pin, 0);
    rt_thread_mdelay(10);
    xl9555_digital_write((rt_uint8_t)tca8418_reset_pin, 1);
}

/**
 * @brief Read data from TCA8418 register(s)
 * @param reg Register address to read from
 * @param data Pointer to store read data
 * @param length Number of bytes to read
 * @return rt_err_t RT_EOK if successful, otherwise error code
 */
static inline rt_err_t TCA8418_ReadRegister(uint8_t reg, uint8_t *data,
                                            uint16_t length)
{
    rt_size_t ret = 0;
    ret =
        rt_i2c_mem_read(tca8418_i2c_bus, TCA8418_I2C_ADDR, reg, 1, data, length);
    if (ret != length)
    {
        LOG_E("read reg data failed");
        return -RT_ERROR;
    }
    return RT_EOK;
}

/**
 * @brief Write data to TCA8418 register(s)
 * @param reg Register address to write to
 * @param data Pointer to data to write
 * @param length Number of bytes to write
 * @return rt_err_t RT_EOK if successful, otherwise error code
 */
static inline rt_err_t TCA8418_WriteRegister(uint8_t reg, uint8_t *data,
                                             uint16_t length)
{
    rt_size_t ret = 0;
    ret =
        rt_i2c_mem_write(tca8418_i2c_bus, TCA8418_I2C_ADDR, reg, 1,
                         data, length);
    if (ret != length)
    {
        LOG_E("write reg addr and data failed");
        return -RT_ERROR;
    }
    return RT_EOK;
}

    #ifdef RT_USING_PM
static rt_err_t tca8418_deinit(void)
{
    rt_pin_irq_enable(tca8418_irq_pin, PIN_IRQ_DISABLE);
    if (tca8418_i2c_bus != RT_NULL)
    {
        rt_device_close((rt_device_t)tca8418_i2c_bus);
        tca8418_i2c_bus = RT_NULL;
    }
    return RT_EOK;
}

static int tca8418_pm_suspend(const struct rt_device *device, uint8_t mode)
{
    tca8418_deinit(); // 关中断 + 关 I2C
    return 0;
}

static void tca8418_pm_resume(const struct rt_device *device, uint8_t mode)
{
    // 重新打开 I2C
    tca8418_i2c_bus = rt_i2c_bus_device_find(TCA8418_I2C_BUS_NAME);
    if (tca8418_i2c_bus != RT_NULL)
    {
        rt_device_open((rt_device_t)tca8418_i2c_bus, RT_DEVICE_OFLAG_RDWR);

        struct rt_i2c_configuration cfg = {
            .mode = 0,
            .addr = 0,
            .timeout = 500,
            .max_hz = 400000,
        };
        rt_i2c_configure(tca8418_i2c_bus, &cfg);
    }

    // 重新配置按键矩阵和中断使能（芯片掉电后寄存器丢失）
    TCA8418_KPConfig();
    TCA8418_EnableInterrupt();

    // 清除残留中断 + 重新配置 GPIO 中断引脚
    uint8_t clr = 0x01;
    TCA8418_WriteRegister(INT_STAT, &clr, 1);

    rt_pin_mode(tca8418_irq_pin, PIN_MODE_INPUT_PULLUP);
    rt_pin_attach_irq(tca8418_irq_pin, PIN_IRQ_MODE_FALLING, tca8418_int_isr,
                      RT_NULL);
    tca8418_enable_irq_and_rescan();
}

static const struct rt_device_pm_ops tca8418_pm_op = {
    .suspend = tca8418_pm_suspend,
    .resume = tca8418_pm_resume,
};
    #endif

static void tca8418_int_isr(void *args)
{
    (void)args;
    rt_pin_irq_enable(tca8418_irq_pin, PIN_IRQ_DISABLE);
    rt_sem_release(key_sem);
}

static void tca8418_enable_irq_and_rescan(void)
{
    rt_pin_irq_enable(tca8418_irq_pin, PIN_IRQ_ENABLE);

    if (rt_pin_read(tca8418_irq_pin) == PIN_LOW)
    {
        rt_pin_irq_enable(tca8418_irq_pin, PIN_IRQ_DISABLE);
        rt_sem_release(key_sem);
    }
}

/**
 * @brief Configure TCA8418 for keypad and GPIO operation
 * @return rt_err_t RT_EOK if successful, otherwise error code
 * @note This function configures the TCA8418 for keypad operation with pins
 * ROW0 and COL6:0.(7 keys in total) It also configures other unused pins as
 * GPIO inputs with pull-up enabled without interrupts.
 */
static inline rt_err_t TCA8418_KPConfig(void)
{
    rt_err_t status;
    uint8_t data = 0x1F; // ROW0[0] = 1 -> Keypad row is selected
    status = TCA8418_WriteRegister(KP_GPIO1, &data, 1);
    if (status != RT_EOK)
    {
        return -RT_ERROR;
    }

    data = 0x0F; // COL6:0[6:0] = 1 -> Keypad columns are selected
    status = TCA8418_WriteRegister(KP_GPIO2, &data, 1);
    if (status != RT_EOK)
    {
        return -RT_ERROR;
    }
    data = 0x1F; // R7:1IE[7:1] = 0 -> Row7:1 interrupts are disabled
    status = TCA8418_WriteRegister(GPIO_INT_EN1, &data, 1);
    if (status != RT_EOK)
    {
        return -RT_ERROR;
    }
    data = 0x0F; // C7IE[7] = 0 -> Column7 interrupt is disabled
    status = TCA8418_WriteRegister(GPIO_INT_EN2, &data, 1);
    if (status != RT_EOK)
    {
        return -RT_ERROR;
    }
    data = 0x00; // C9:8IE[1:0] = 0 -> Column9:8 interrupts are disabled
    status = TCA8418_WriteRegister(GPIO_INT_EN3, &data, 1);
    if (status != RT_EOK)
    {
        return -RT_ERROR;
    }

    uint8_t kp_gpio1, kp_gpio2;
    status = TCA8418_ReadRegister(KP_GPIO1, &kp_gpio1, 1);
    if (status != RT_EOK)
    {
        return -RT_ERROR;
    }
    status = TCA8418_ReadRegister(KP_GPIO2, &kp_gpio2, 1);
    if (status != RT_EOK)
    {
        return -RT_ERROR;
    }
    LOG_D("KP_GPIO1=0x%02X KP_GPIO2=0x%02X", kp_gpio1, kp_gpio2);

    return RT_EOK;
}

/**
 * @brief Enable TCA8418 key events interrupt
 * @return rt_err_t RT_EOK if successful, otherwise error code
 */
static inline rt_err_t TCA8418_EnableInterrupt(void)
{
    rt_err_t status;
    uint8_t data = 0x01; // KE_IEN[0] = 1
    status = TCA8418_WriteRegister(CFG, &data, 1);
    if (status != RT_EOK)
    {
        return -RT_ERROR;
    }

    status = TCA8418_ReadRegister(CFG, &data, 1);
    if (status != RT_EOK)
    {
        return -RT_ERROR;
    }

    if (data != 0x01)
    {
        LOG_D("CFG=0x%02X", data);
        return -RT_ERROR;
    }
    return RT_EOK;
}

static void key_scan_work(void)
{
    uint8_t keyEvents[TCA8418_KEY_EVENT_MAX]; // Array to store key events
    uint8_t numEvents;     // Number of events actually read

    while (TCA8418_ReadKeyEvents(keyEvents, &numEvents) == RT_EOK &&
           numEvents > 0)
    {
        // Process each event
        for (int i = 0; i < numEvents; i++)
        {
            uint8_t keyNumber = keyEvents[i] & 0x7F;         // Bits 6:0
            uint8_t isPress = (keyEvents[i] & 0x80) ? 1 : 0; // Bit 7

            if (keyNumber == 0U || keyNumber >= 81U)
                continue;

            if (isPress || tca8418_report_releases)
            {
                key_board_event_msg_t keyEvent;

                keyEvent.code = keyNumber;
                keyEvent.is_long_press = false;
                keyEvent.is_release = !isPress;

                if (rt_mq_send(key_mq, &keyEvent, sizeof(keyEvent)) != RT_EOK)
                {
                    key_board_event_msg_t dropEvent;
                    rt_mq_recv(key_mq, &dropEvent, sizeof(dropEvent),
                               RT_WAITING_NO);
                    rt_mq_send(key_mq, &keyEvent, sizeof(keyEvent));
                }
            }
        }
    }
    tca8418_enable_irq_and_rescan();
}

static void key_thread_entry(void *param)
{
    rt_tick_t poll_ticks =
        rt_tick_from_millisecond(TCA8418_FALLBACK_POLL_MS);

    (void)param;
    while (1)
    {
        /* The IRQ remains the fast path. The bounded wait also recovers when
         * a falling edge is missed while the TCA8418 FIFO already has data. */
        rt_sem_take(key_sem, poll_ticks);
    #ifdef RT_USING_PM
        rt_pm_request(PM_SLEEP_MODE_IDLE);
        key_scan_work();
        rt_pm_release(PM_SLEEP_MODE_IDLE);
    #else
        key_scan_work();
    #endif
    }
}
/**
 * @brief Initialize TCA8418 with key events interrupt enabled
 * @return rt_err_t RT_EOK if successful, otherwise error code
 */

#ifdef T_DISPLAY_SF32_AUTO
rt_err_t key_board_tca8418_init_with_pins(int irq_pin, int reset_pin)
{
    if (irq_pin < 0 || irq_pin > 255 ||
        reset_pin < -1 || reset_pin > 15)
        return -RT_EINVAL;
    if (tca8418_initialized)
        return (tca8418_irq_pin != irq_pin || tca8418_reset_pin != reset_pin)
                   ? -RT_EBUSY : RT_EOK;
    tca8418_irq_pin = irq_pin;
    tca8418_reset_pin = reset_pin;
    pins_configured = RT_TRUE;
    return key_board_tca8418_init();
}
#endif

rt_err_t key_board_tca8418_init(void)
{
#ifdef T_DISPLAY_SF32_AUTO
    if (!pins_configured)
        return -RT_EINVAL;
#endif
    if (tca8418_initialized)
        return RT_EOK;

    if (tca8418_irq_pin < 0)
        return -RT_EINVAL;
    if (xl9555_init() != RT_EOK)
        return -RT_ERROR;
    tac8418_reset();
    key_sem = rt_sem_create("key_sem", 0, RT_IPC_FLAG_FIFO);
    if (key_sem == RT_NULL)
    {
        LOG_E("Create keyboard semaphore failed");
        return -RT_ENOMEM;
    }

    key_mq = rt_mq_create("key_mq", sizeof(key_board_event_msg_t), 10,
                          RT_IPC_FLAG_FIFO);
    if (key_mq == RT_NULL)
    {
        LOG_E("Create message queue failed");
        return -1;
    }

    tca8418_i2c_bus = rt_i2c_bus_device_find(TCA8418_I2C_BUS_NAME);
    if (tca8418_i2c_bus == RT_NULL)
    {
        LOG_E("find %s device failed", TCA8418_I2C_BUS_NAME);
        return -RT_ERROR;
    }
    else
    {
        LOG_I("find %s device success", TCA8418_I2C_BUS_NAME);
    }

    if (rt_device_open((rt_device_t)tca8418_i2c_bus, RT_DEVICE_OFLAG_RDWR) !=
        RT_EOK)
    {
        LOG_E("open %s device failed", TCA8418_I2C_BUS_NAME);
        return -RT_ERROR;
    }
    else
    {
        LOG_I("open %s device success", TCA8418_I2C_BUS_NAME);
    }

    struct rt_i2c_configuration configuration = {
        .mode = 0,
        .addr = 0,
        .timeout = 500,   // Waiting for timeout period (ms)
        .max_hz = 400000, // I2C rate (hz)
    };
    rt_i2c_configure(tca8418_i2c_bus, &configuration);

    rt_err_t status;
    status = TCA8418_KPConfig();
    if (status != RT_EOK)
    {
        log_e("TCA8418_KPConfig failed");
        // rt_device_close((rt_device_t)tca8418_i2c_bus);
        return -RT_ERROR;
    }
    status = TCA8418_EnableInterrupt();
    if (status != RT_EOK)
    {
        log_e("TCA8418_EnableInterrupt failed");
        return -RT_ERROR;
    }

    uint8_t dummy, count;
    TCA8418_ReadRegister(KEY_LCK_EC, &count, 1);
    count &= TCA8418_EVENT_COUNT_MASK;
    for (uint8_t i = 0; i < count && i < TCA8418_KEY_EVENT_MAX; i++)
        TCA8418_ReadRegister(KEY_EVENT_A, &dummy, 1);
    // 清除中断状态位
    uint8_t clr = 0x01;
    TCA8418_WriteRegister(INT_STAT, &clr, 1);

    rt_pin_mode(tca8418_irq_pin, PIN_MODE_INPUT_PULLUP);
    rt_pin_attach_irq(tca8418_irq_pin, PIN_IRQ_MODE_FALLING, tca8418_int_isr,
                      RT_NULL);
    tca8418_enable_irq_and_rescan();

    rt_thread_t tid = rt_thread_create(
        "key", key_thread_entry, RT_NULL, TCA8418_THREAD_STACK_SIZE,
        RT_THREAD_PRIORITY_HIGH, 10);
    if (tid == RT_NULL || rt_thread_startup(tid) != RT_EOK)
    {
        LOG_E("Start keyboard scan thread failed");
        return -RT_ERROR;
    }

    #ifdef RT_USING_PM
    rt_pm_device_register(NULL, &tca8418_pm_op);
    #endif
    tca8418_initialized = RT_TRUE;
    return RT_EOK;
}

rt_mq_t key_board_get_mq(void)
{
    if (key_mq != RT_NULL)
        return key_mq;
    else
        return RT_NULL;
}

/**
 * @brief Read key events from TCA8418 FIFO
 * @param keyEvents Array to store key events (up to 10 events)
 * @param numEvents Pointer to store number of events read
 * @return rt_err_t RT_EOK if successful, otherwise error code
 * @note This function reads all pending key events from the FIFO.
 *       Each event is stored as a byte where:
 *       - Bits 6:0 indicate the key number (0-80 for keypad, 97-114 for GPIO)
 *       - Bit 7 indicates event type (0=release, 1=press)
 */
rt_err_t TCA8418_ReadKeyEvents(uint8_t *keyEvents, uint8_t *numEvents)
{
    rt_err_t status;
    uint8_t eventCount;
    uint8_t clear = 0x01;

    if (keyEvents == RT_NULL || numEvents == RT_NULL)
        return -RT_EINVAL;

    /*
     * The FIFO count is authoritative. A key can enter the FIFO between
     * reading the count and clearing KE_INT, leaving data without KE_INT set.
     */
    status = TCA8418_ReadRegister(KEY_LCK_EC, &eventCount, 1);
    if (status != RT_EOK)
        return -RT_ERROR;
    eventCount &= TCA8418_EVENT_COUNT_MASK;

    if (eventCount == 0U)
    {
        /* Clear the old IRQ, then check for an event that raced with it. */
        status = TCA8418_WriteRegister(INT_STAT, &clear, 1);
        if (status != RT_EOK)
            return -RT_ERROR;

        status = TCA8418_ReadRegister(KEY_LCK_EC, &eventCount, 1);
        if (status != RT_EOK)
            return -RT_ERROR;
        eventCount &= TCA8418_EVENT_COUNT_MASK;

        if (eventCount == 0U)
        {
            *numEvents = 0U;
            return RT_EOK;
        }
    }

    /* Limit to maximum events that fit into caller buffer */
    if (eventCount > TCA8418_KEY_EVENT_MAX)
        eventCount = TCA8418_KEY_EVENT_MAX;

    /* Read all events from FIFO */
    for (uint8_t i = 0; i < eventCount; i++)
    {
        status = TCA8418_ReadRegister(KEY_EVENT_A, &keyEvents[i], 1);
        if (status != RT_EOK)
            return -RT_ERROR;
    }
    *numEvents = eventCount;

    /* Clear the interrupt by writing 1 to KE_INT bit */
    status = TCA8418_WriteRegister(INT_STAT, &clear, 1);
    if (status != RT_EOK)
        return -RT_ERROR;
    return RT_EOK;
}

/**
 * @brief Lock TCA8418 keypad except POWER key
 * @return rt_err_t RT_EOK if successful, otherwise error code
 * @note This function disables all keypad columns except column 0 (POWER key)
 */
rt_err_t TCA8418_LockKeypad(void)
{
    rt_err_t status;
    uint8_t data;
    /* Enable only column 0 (POWER key) for keypad operation */
    data = 0x01; // COL0[0] = 1 -> Enable column 0 for keypad
    status = TCA8418_WriteRegister(KP_GPIO2, &data, 1);
    if (status != RT_EOK)
    {
        return -RT_ERROR;
    }
    /* Disable interrupt for all columns except column 0 */
    data = 0x7F; // C7:1IE[7:1] = 0 -> Disable interrupts for columns 1-7
    status = TCA8418_WriteRegister(GPIO_INT_EN2, &data, 1);
    if (status != RT_EOK)
    {
        return -RT_ERROR;
    }
    return RT_EOK;
}

/**
 * @brief Unlock TCA8418 keypad
 * @return rt_err_t RT_EOK if successful, otherwise error code
 * @note This function enables all keypad columns (0-6) and their interrupts
 */
rt_err_t TCA8418_UnlockKeypad(void)
{
    rt_err_t status;
    uint8_t data;
    /* Enable all columns (0-6) for keypad operation */
    data = 0x7F; // COL6:0[6:0] = 1 -> Enable columns 0-6 for keypad
    status = TCA8418_WriteRegister(KP_GPIO2, &data, 1);
    if (status != RT_EOK)
    {
        return -RT_ERROR;
    }
    /* Disable interrupt for column 7 */
    data = 0x7F; // C7IE[7] = 0 -> Disable interrupt for column 7
    status = TCA8418_WriteRegister(GPIO_INT_EN2, &data, 1);
    if (status != RT_EOK)
    {
        return -RT_ERROR;
    }
    return RT_EOK;
}

#endif
