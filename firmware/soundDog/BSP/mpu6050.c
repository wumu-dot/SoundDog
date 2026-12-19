/**
 * @file    mpu6050.c
 * @brief   MPU6050 振动通道驱动（I2C2 独立总线，PF1=SCL / PF0=SDA）
 *
 * 为什么自建 I2C2 初始化（照 BSP/sht30.c 的 I2C3 样板）：
 *   Src/i2c.c 的 HAL_I2C_MspInit 只处理 Instance == I2C1，
 *   对 I2C2 不做任何事 ⇒ 本驱动自行完成 GPIOF/I2C2 时钟与引脚复用。
 *
 * 硬件前提（已核）：
 *   PF1 = I2C2_SCL (AF4)   PF0 = I2C2_SDA (AF4)
 *   两脚在 gpio.c 中原始配置为 ANALOG（未占用）；FMC 业务代码未使用。
 *   GPIO_AF4_I2C2 见 Drivers/.../stm32f4xx_hal_gpio_ex.h:84
 *
 * 数据处理口径（FEAT-A7-05 §3.2）：
 *   1) 上电静止 2 s 取三轴均值当重力零点
 *   2) 每帧去重力后算合成加速度 a = sqrt(ax²+ay²+az²)
 *   3) 1 s 窗口内统计 RMS 与峰值，换算 mg（±8 g ⇒ 4096 LSB/g，mg = raw×125/512）
 *   4) 写 g_vib_rms / g_vib_peak（0~5000 钳位）
 *
 * ⚠️ 采样节拍用 vTaskDelayUntil 固定 2 ms。若任务被更高优先级抢占，
 *    实际样本数 N 会小于 500 —— 因此每窗口打印实际 N，便于发现退化。
 *    RMS 是统计量，N 略低不影响趋势；但 N 显著偏低（<300）说明被饿死。
 */
#include "stm32f4xx_hal.h"
#include "FreeRTOS.h"
#include "task.h"
#include <math.h>
#include <stdio.h>
#include "mpu6050.h"
#include "pin_config.h"      /* MPU_I2C_SCL_PIN / MPU_I2C_SDA_PIN 等引脚宏的唯一来源
                              * （与 BSP/oled_drv.c 同一做法；2026-12-14 补 include，
                              *  总线恢复函数需要按宏操作 SCL/SDA） */

/* ---------------- 寄存器 ---------------- */
#define REG_SMPLRT_DIV      0x19u
#define REG_CONFIG          0x1Au
#define REG_ACCEL_CONFIG    0x1Cu
#define REG_ACCEL_XOUT_H    0x3Bu
#define REG_PWR_MGMT_1      0x6Bu
#define REG_WHO_AM_I        0x75u

#define MPU_ADDR8           (MPU6050_ADDR << 1)
#define MPU_TMO_MS          20u

/* ---------------- 采样与窗口 ----------------
 * ⚠️ 采样率推导（RM-MPU-6000A Rev4.0 §4.2/§4.3，2026-11-25 核对）：
 *    Sample Rate = Gyroscope Output Rate / (1 + SMPLRT_DIV)
 *    Gyro Output Rate = 8 kHz when DLPF_CFG = 0 or 7；1 kHz when DLPF_CFG = 1~6
 *    本驱动取 DLPF_CFG = 0（带宽 260 Hz，芯片上限）
 *      ⇒ Fs = 8 kHz ⇒ SMPLRT_DIV = 15 得 8000/(1+15) = 500 Hz  ✓
 *    ⛔ 若误写 SMPLRT_DIV=1，会得到 4000 Hz；而手册明示
 *       "accelerometer output rate is 1 kHz … sample may be output more than once"
 *       ⇒ 每 4 个读数有 3 个重复，严重污染 RMS/峰值统计。 */
#define REG_SMPLRT_DIV_VAL  0x0Fu            /* 8 kHz / (1+15) = 500 Hz */
#define REG_CONFIG_VAL      0x00u            /* DLPF_CFG=0 → Accel 260 Hz（芯片上限）*/
#define REG_ACCEL_CFG_VAL   0x10u            /* AFS_SEL=2 → ±8 g，4096 LSB/g */
#define REG_PWR_MGMT_VAL    0x01u            /* 清 SLEEP + CLKSEL=1（PLL 由 X 轴陀螺参考）
                                              * 手册原文：highly recommended，用陀螺作参考可提高稳定性；
                                              * ⛔ 写 0x00 会退回内部 8 MHz RC，频率随温漂 */

#define SAMPLE_HZ           500u
#define SAMPLE_MS           2u                       /* 1000/500 */
#define WIN_SAMPLES         SAMPLE_HZ                /* 1 s 窗口 */
#define CAL_SAMPLES         (SAMPLE_HZ * 2u)         /* 2 s 零标定 */
#define LSB_PER_G           4096.0f                  /* ±8 g */
#define MG_PER_LSB          (1000.0f / LSB_PER_G)
#define VIB_MAX_MG          5000u
#define CLIP_LSB            32000  /* ±8g 满量程 32768，留 2.3% 余量判削顶 */

/* 上电时序（RM-MPU-6000A / 产品规格书）：复位后 100 ms、唤醒后 ≥30 ms 再配置 */
#define RESET_WAIT_MS       100u
#define WAKE_WAIT_MS        50u

/* ---------------- 状态 ---------------- */
static I2C_HandleTypeDef s_hi2c2;
static uint8_t  s_present = 0u;
static uint8_t  s_zero_valid = 0u;   /* D1（2026-12-19）：s_zero 是否已标定过。 */
static float    s_zero[3] = {0.0f, 0.0f, 0.0f};

volatile uint16_t g_vib_rms  = 0u;
volatile uint16_t g_vib_peak = 0u;

/* ================================================================
 * I2C2 引脚与时钟（CubeMX 的 HAL_I2C_MspInit 不管 I2C2）
 * ================================================================ */
static void mpu_gpio_i2c2_init(void)
{
    GPIO_InitTypeDef g = {0};

    __HAL_RCC_GPIOF_CLK_ENABLE();
    __HAL_RCC_I2C2_CLK_ENABLE();

    /* PF1 —— I2C2_SCL */
    g.Pin       = GPIO_PIN_1;
    g.Mode      = GPIO_MODE_AF_OD;          /* I2C 必须开漏 */
    g.Pull      = GPIO_PULLUP;
    /* 🔴 2026-12-14 修正：此处原为 GPIO_SPEED_FREQ_VERY_HIGH（100 MHz 摆率）。
     * 依据 CubeMX 对 I2C1（OLED，已在跑）生成的是 GPIO_SPEED_FREQ_HIGH；
     * 400 kHz 开漏总线 + 杜邦线用 VERY_HIGH 会产生振铃/过冲，造成"平时能通、
     * 受扰动即失联"的边际通信。现对齐权威生成配置。 */
    g.Speed     = GPIO_SPEED_FREQ_HIGH;
    g.Alternate = GPIO_AF4_I2C2;
    HAL_GPIO_Init(GPIOF, &g);

    /* PF0 —— I2C2_SDA */
    g.Pin       = GPIO_PIN_0;
    HAL_GPIO_Init(GPIOF, &g);
}

/* ================================================================
 * 总线恢复（stuck-bus recovery）—— 2026-12-16 按 Stack 权威做法重写
 *
 * 为什么需要：
 *   源① HAL 源码：SDA 被从机拉住时，HAL_I2C_IsDeviceReady 的
 *        I2C_WaitOnFlagUntilTimeout(I2C_FLAG_BUSY, SET, ...) 永不通过 ⇒ 一直返回 HAL_BUSY。
 *   源② StackOverflow #51504229（STM32 I2C BUSY 恢复）：
 *        「provide between 8 and 12 clocks ... after every clock you need to check
 *          if the SDA line has been released ... After this is good to reset the I2C
 *          peripheral.」
 *        ⇒ 逐拍复查 SDA、8~12 拍、恢复后**复位外设**（原版盲打 9 拍、不复位 → 仍 BUSY）。
 *   源③ StackOverflow #63881749（ST 勘误工作区）：
 *        恢复后加 `__HAL_RCC_I2C2_FORCE_RESET() / ..._RELEASE_RESET()` 强制复位外设
 *        （清残留 BUSY 标志）。
 *   源④ Arduino StackExchange #46680（STOP 标准写法）：
 *        「take CLK low, then take SDA low, then take CLK high, and finally allow
 *          SDA to transition low->high while CLK is high.」
 *
 * 做法：先关 I2C 外设，把两脚当开漏 GPIO；SDA 为低时逐拍打时钟（≤12），
 *       每拍后读 SDA，释放即停；再按标准序列发 STOP；最后强制复位 I2C2 外设。
 * 调用时机：每次 HAL_I2C_Init 之前（此时 State 已由 DeInit 打回 RESET）。
 * ================================================================ */
static void mpu_i2c2_bus_recover(void)
{
    GPIO_InitTypeDef g = {0};
    uint8_t i;

    if (s_hi2c2.Instance == NULL) {
        return;
    }
    __HAL_I2C_DISABLE(&s_hi2c2);            /* 交出引脚控制权 */

    g.Mode  = GPIO_MODE_OUTPUT_OD;          /* 开漏：只拉低，不硬推高 */
    g.Pull  = GPIO_PULLUP;
    g.Speed = GPIO_SPEED_FREQ_HIGH;

    g.Pin = MPU_I2C_SCL_PIN;
    HAL_GPIO_Init(MPU_I2C_SCL_PORT, &g);
    g.Pin = MPU_I2C_SDA_PIN;
    HAL_GPIO_Init(MPU_I2C_SDA_PORT, &g);

    /* 两线先都放高（开漏 + 上拉 ⇒ 实际高电平） */
    HAL_GPIO_WritePin(MPU_I2C_SDA_PORT, MPU_I2C_SDA_PIN, GPIO_PIN_SET);
    HAL_GPIO_WritePin(MPU_I2C_SCL_PORT, MPU_I2C_SCL_PIN, GPIO_PIN_SET);
    vTaskDelay(pdMS_TO_TICKS(1));

    if (HAL_GPIO_ReadPin(MPU_I2C_SDA_PORT, MPU_I2C_SDA_PIN) == GPIO_PIN_RESET) {
        uint8_t released = 0u;
        printf("[MPU] bus STUCK (SDA low) -> recover: up to 12 clocks, check SDA each\r\n");

        /* 逐拍打时钟，每拍后检查 SDA 是否被从机释放（SO #51504229） */
        for (i = 0u; i < 12u; i++) {
            HAL_GPIO_WritePin(MPU_I2C_SCL_PORT, MPU_I2C_SCL_PIN, GPIO_PIN_RESET);
            vTaskDelay(pdMS_TO_TICKS(1));
            HAL_GPIO_WritePin(MPU_I2C_SCL_PORT, MPU_I2C_SCL_PIN, GPIO_PIN_SET);
            vTaskDelay(pdMS_TO_TICKS(1));
            if (HAL_GPIO_ReadPin(MPU_I2C_SDA_PORT, MPU_I2C_SDA_PIN) == GPIO_PIN_SET) {
                released = 1u;
                printf("[MPU] SDA released after %u clock(s)\r\n", (unsigned)(i + 1u));
                break;
            }
        }
        if (released == 0u) {
            printf("[MPU] SDA still low after 12 clocks (slave not releasing)\r\n");
        }

        /* 标准 STOP：SCL低 → SDA低 → SCL高 → SDA高（Arduino SE #46680） */
        HAL_GPIO_WritePin(MPU_I2C_SCL_PORT, MPU_I2C_SCL_PIN, GPIO_PIN_RESET);
        vTaskDelay(pdMS_TO_TICKS(1));
        HAL_GPIO_WritePin(MPU_I2C_SDA_PORT, MPU_I2C_SDA_PIN, GPIO_PIN_RESET);
        vTaskDelay(pdMS_TO_TICKS(1));
        HAL_GPIO_WritePin(MPU_I2C_SCL_PORT, MPU_I2C_SCL_PIN, GPIO_PIN_SET);
        vTaskDelay(pdMS_TO_TICKS(1));
        HAL_GPIO_WritePin(MPU_I2C_SDA_PORT, MPU_I2C_SDA_PIN, GPIO_PIN_SET);
        vTaskDelay(pdMS_TO_TICKS(1));
        printf("[MPU] bus recovery STOP sent (SDA=%u)\r\n",
               (unsigned)HAL_GPIO_ReadPin(MPU_I2C_SDA_PORT, MPU_I2C_SDA_PIN));
    }

    /* 强制复位 I2C2 外设：清残留 BUSY 标志（SO #63881749 / ST 勘误工作区）。
     * 少了这一步，即使 SDA 已释放，BUSY 标志残留也会让 IsDeviceReady 恒返 HAL_BUSY。 */
    __HAL_RCC_I2C2_FORCE_RESET();
    vTaskDelay(pdMS_TO_TICKS(2));
    __HAL_RCC_I2C2_RELEASE_RESET();
    vTaskDelay(pdMS_TO_TICKS(2));
}

/* ---------------- 基本读写 ---------------- */
static int mpu_write_reg(uint8_t reg, uint8_t val)
{
    return (HAL_I2C_Mem_Write(&s_hi2c2, MPU_ADDR8, reg,
                              I2C_MEMADD_SIZE_8BIT, &val, 1u, MPU_TMO_MS) == HAL_OK)
           ? 0 : -1;
}

static int mpu_read_regs(uint8_t reg, uint8_t *buf, uint16_t len)
{
    return (HAL_I2C_Mem_Read(&s_hi2c2, MPU_ADDR8, reg,
                             I2C_MEMADD_SIZE_8BIT, buf, len, MPU_TMO_MS) == HAL_OK)
           ? 0 : -1;
}

/* ================================================================
 * 初始化
 * ================================================================ */
int mpu6050_init(void)
{
    uint8_t who = 0u;
    HAL_StatusTypeDef st;

    s_present = 0u;

    /* ① 先把句柄打回 RESET。
     *    源①：HAL_I2C_Init() 仅在 hi2c->State == HAL_I2C_STATE_RESET 时才真正配置外设；
     *    首次初始化后 State=READY ⇒ 后续重试直接跳过配置块，等于空操作。
     *    ⇒ 必须 DeInit 才能让下一次 Init 真正生效。 */
    if (s_hi2c2.Instance != NULL) {
        (void)HAL_I2C_DeInit(&s_hi2c2);
    }

    s_hi2c2.Instance             = I2C2;
    /* 时钟速率：400 kHz（B1 实验已于 2026-12-16 16:4x 否定 100 kHz：180 s 内
     * bus STUCK ×8 / VIB 0 行 / calibrate n=87，明显更差 ⇒ 退回 400 kHz）。
     * 依据：PS-MPU-6000A 支持 400 kHz；B1 见验证清单 B1。 */
    s_hi2c2.Init.ClockSpeed      = 400000u;
    s_hi2c2.Init.DutyCycle       = I2C_DUTYCYCLE_2;
    s_hi2c2.Init.OwnAddress1     = 0u;
    s_hi2c2.Init.AddressingMode  = I2C_ADDRESSINGMODE_7BIT;
    s_hi2c2.Init.DualAddressMode = I2C_DUALADDRESS_DISABLE;
    s_hi2c2.Init.OwnAddress2     = 0u;
    s_hi2c2.Init.GeneralCallMode = I2C_GENERALCALL_DISABLE;
    s_hi2c2.Init.NoStretchMode   = I2C_NOSTRETCH_DISABLE;

    /* ② 引脚/时钟 + 总线恢复 + 恢复复用，三步顺序不能颠倒：
     *    先开时钟（否则访问 I2C2 寄存器无时钟）、再打拍（引脚要临时变 GPIO）、
     *    最后配回复用（HAL_I2C_Init 需要 AF 已就位）。 */
    mpu_gpio_i2c2_init();
    mpu_i2c2_bus_recover();
    mpu_gpio_i2c2_init();

    st = HAL_I2C_Init(&s_hi2c2);
    if (st != HAL_OK) {
        printf("[MPU] I2C2 init fail st=%d\r\n", (int)st);
        return -1;
    }

    /* ③ 探测：区分三种失败原因，不再一律报 "no ACK"（源①：返回值语义不同） */
    st = HAL_I2C_IsDeviceReady(&s_hi2c2, MPU_ADDR8, 3u, MPU_TMO_MS);
    if (st != HAL_OK) {
        const char *why = (st == HAL_BUSY)    ? "BUSY(总线被拉死)" :
                          (st == HAL_TIMEOUT) ? "TIMEOUT(器件不应答)" :
                                                "ERROR(无 ADDR)";
        printf("[MPU] probe fail st=%d %s @0x%02X\r\n",
               (int)st, why, (unsigned)MPU6050_ADDR);
        return -1;
    }

    /* ② WHO_AM_I 必须回 0x68（低 7 位），否则是别的片子或地址不对 */
    if (mpu_read_regs(REG_WHO_AM_I, &who, 1u) != 0) {
        printf("[MPU] WHO_AM_I read fail\r\n");
        return -1;
    }
    if ((who & 0x7Eu) != (MPU6050_ADDR & 0x7Eu)) {
        printf("[MPU] WHO_AM_I=0x%02X, expect 0x68\r\n", (unsigned)who);
        return -1;
    }

    /* ③ 配置序列（顺序与等待时间均有手册依据）
     *   1) DEVICE_RESET=1 使寄存器回到已知默认态，再等 100 ms
     *   2) 清 SLEEP + 选 PLL(X gyro) 作时钟源，等 50 ms 让陀螺稳定
     *   3) 依次写 ODR 分频 / DLPF / 量程 */
    if (mpu_write_reg(REG_PWR_MGMT_1, 0x80u) != 0) { printf("[MPU] reset fail\r\n"); return -1; }
    vTaskDelay(pdMS_TO_TICKS(RESET_WAIT_MS));

    if (mpu_write_reg(REG_PWR_MGMT_1, REG_PWR_MGMT_VAL) != 0) {
        printf("[MPU] wake fail\r\n"); return -1;
    }
    vTaskDelay(pdMS_TO_TICKS(WAKE_WAIT_MS));

    if (mpu_write_reg(REG_SMPLRT_DIV,   REG_SMPLRT_DIV_VAL) != 0) { printf("[MPU] ODR fail\r\n");   return -1; }
    if (mpu_write_reg(REG_CONFIG,       REG_CONFIG_VAL)     != 0) { printf("[MPU] DLPF fail\r\n");  return -1; }
    if (mpu_write_reg(REG_ACCEL_CONFIG, REG_ACCEL_CFG_VAL)  != 0) { printf("[MPU] range fail\r\n"); return -1; }

    s_present = 1u;
    printf("[MPU] ok: WHO_AM_I=0x%02X  SMPLRT_DIV=%u (Fs=8k/%u=500Hz) DLPF=%u(260Hz) AFS=+-8g CLKSEL=PLL-Xgyro\r\n",
           (unsigned)who, (unsigned)REG_SMPLRT_DIV_VAL,
           (unsigned)(REG_SMPLRT_DIV_VAL + 1u), (unsigned)REG_CONFIG_VAL);

    /* ④ 配置读回校验（FEAT-A7-08 AC-2，强制项）
     *    写进去 ≠ 生效：寄存器可能被复位/被其他逻辑覆盖/写时序不对。
     *    只有读回一致才算配置成功——否则后面采到的数据不可信。 */
    {
        uint8_t rb[4] = {0xFFu, 0xFFu, 0xFFu, 0xFFu};
        const uint8_t regs[4] = {REG_PWR_MGMT_1, REG_SMPLRT_DIV, REG_CONFIG, REG_ACCEL_CONFIG};
        const uint8_t want[4] = {REG_PWR_MGMT_VAL, REG_SMPLRT_DIV_VAL,
                                 REG_CONFIG_VAL, REG_ACCEL_CFG_VAL};
        uint8_t mism = 0u;

        for (uint8_t k = 0u; k < 4u; k++) {
            if (mpu_read_regs(regs[k], &rb[k], 1u) != 0) {
                rb[k] = 0xFFu;
            }
            if (rb[k] != want[k]) {
                mism++;
            }
        }
        printf("[MPU] readback: 6B=%02X(期望%02X) 19=%02X(%02X) 1A=%02X(%02X) 1C=%02X(%02X) %s\r\n",
               (unsigned)rb[0], (unsigned)want[0],
               (unsigned)rb[1], (unsigned)want[1],
               (unsigned)rb[2], (unsigned)want[2],
               (unsigned)rb[3], (unsigned)want[3],
               (mism == 0u) ? "OK" : "MISMATCH");

        if (mism != 0u) {
            printf("[MPU] config mismatch: %u/4 —— 数据不可信，任务将不采集\r\n", (unsigned)mism);
            s_present = 0u;
            return -1;
        }
    }

    return 0;
}

int mpu6050_present(void)
{
    return (s_present != 0u) ? 1 : 0;
}

/* ================================================================
 * 零标定：静止 2 s 取三轴均值（去重力）
 * ================================================================ */
static void mpu_calibrate(void)
{
    uint8_t  buf[6];
    int32_t  sum[3] = {0, 0, 0};
    uint16_t n = 0u;
    TickType_t last = xTaskGetTickCount();

    for (uint16_t i = 0u; i < CAL_SAMPLES; i++) {
        if (mpu_read_regs(REG_ACCEL_XOUT_H, buf, 6u) == 0) {
            sum[0] += (int16_t)(((uint16_t)buf[0] << 8) | buf[1]);
            sum[1] += (int16_t)(((uint16_t)buf[2] << 8) | buf[3]);
            sum[2] += (int16_t)(((uint16_t)buf[4] << 8) | buf[5]);
            n++;
        }
        vTaskDelayUntil(&last, pdMS_TO_TICKS(SAMPLE_MS));
    }

    if (n == 0u) {
        s_zero[0] = s_zero[1] = s_zero[2] = 0.0f;
        s_zero_valid = 0u;
        printf("[MPU] calibrate: no sample, zero=0\r\n");
        return;
    }
    for (uint8_t k = 0u; k < 3u; k++) {
        s_zero[k] = (float)sum[k] / (float)n;
    }
    s_zero_valid = 1u;

    /* 自检（FEAT-A7-08 S3）：静止时合成重力应为 1 g = 4096 LSB（±8 g 档）。
     * 偏离过大 ⇒ 标定期间有振动/倾斜，或量程配置不对 ⇒ 基线不可用，必须重标。
     *
     * 🔴 2026-12-14 修正：原用 %.1f / %.0f 打印，但本工程链接 -specs=nano.specs
     *    且**未加 -u _printf_float** ⇒ newlib-nano 的 %f 输出空串，日志变成
     *    `zero=(,,) LSB |g|= OUT-OF-RANGE`，把成功的标定显示成失败（假报警）。
     *    按项目既有约定（见 App/main.c:163「整数化打印，nano.specs 无 %f」）
     *    改为整数打印；零偏以整数 LSB 表示，精度足够（1 LSB = 0.244 mg）。
     *    ⛔ 不采用加 -u _printf_float：会增大 flash 且浮点 printf 栈需求大，
     *       本任务栈仅 1024 B，有溢出风险。 */
    {
        float mag = sqrtf(s_zero[0] * s_zero[0] + s_zero[1] * s_zero[1] + s_zero[2] * s_zero[2]);
        float lo = 4096.0f * 0.90f;
        float hi = 4096.0f * 1.10f;
        /* 四舍五入到整数 LSB（对负数同样正确） */
        int z0 = (int)(s_zero[0] + (s_zero[0] >= 0.0f ? 0.5f : -0.5f));
        int z1 = (int)(s_zero[1] + (s_zero[1] >= 0.0f ? 0.5f : -0.5f));
        int z2 = (int)(s_zero[2] + (s_zero[2] >= 0.0f ? 0.5f : -0.5f));
        int g  = (int)(mag + 0.5f);
        printf("[MPU] calibrate done n=%u zero=(%d,%d,%d) LSB |g|=%d %s\r\n",
               (unsigned)n, z0, z1, z2, g,
               (mag >= lo && mag <= hi) ? "OK" : "OUT-OF-RANGE(expect 4096+-10%)");
    }
}

/* ================================================================
 * 任务：500 Hz 采样 → 1 s 窗口结算
 * ================================================================ */
void mpu6050_task(void *argument)
{
    (void)argument;

    uint8_t  buf[6];
    float    acc_sq = 0.0f;     /* Σ(ax²+ay²+az²)，单位 LSB² */
    float    peak_lsb = 0.0f;
    uint16_t n = 0u;
    uint16_t clip = 0u;
    uint16_t bad = 0u;      /* D2（2026-12-20）：本窗连续读失败计数（>=20 提前放弃） */
    TickType_t last = xTaskGetTickCount();

    for (;;) {
        /* 器件不在：每 10 s 重试一次，支持后接线 */
        if (s_present == 0u) {
            if (mpu6050_init() != 0) {
                vTaskDelay(pdMS_TO_TICKS(10000u));
                continue;
            }
            /* D1（2026-12-19）：只有首次（无有效零偏）才做 2 s 标定；拍线重探沿用上次 s_zero，
             * 省 2 s，尽快恢复采样。若模块被移动/换过 ⇒ 断电重启（s_zero_valid 清零）重新标定。 */
            if (s_zero_valid == 0u) {
                mpu_calibrate();
            }
            last = xTaskGetTickCount();
        }

        /* 一个窗口 = WIN_SAMPLES 次采样（名义 1 s） */
        acc_sq = 0.0f;
        peak_lsb = 0.0f;
        n = 0u;
        clip = 0u;
        bad = 0u;

        for (uint16_t i = 0u; i < WIN_SAMPLES; i++) {
            /* D4（2026-12-20）：单次读失败先重试 1 次再判失败——把偶发单点 NACK/超时
             * 造成的“部分窗”救回来（代价：真卡死时每次失败多花一个超时 ~20 ms）。 */
            if ((mpu_read_regs(REG_ACCEL_XOUT_H, buf, 6u) == 0) ||
                (mpu_read_regs(REG_ACCEL_XOUT_H, buf, 6u) == 0)) {
                int16_t r0 = (int16_t)(((uint16_t)buf[0] << 8) | buf[1]);
                int16_t r1 = (int16_t)(((uint16_t)buf[2] << 8) | buf[3]);
                int16_t r2 = (int16_t)(((uint16_t)buf[4] << 8) | buf[5]);

                /* 削顶检测（±8 g ⇒ 满量程 32768 LSB）：接近满量程说明量程不够，
                 * RMS/峰值会被低估（方波化），必须显式告警而不是照常输出。 */
                if (r0 > CLIP_LSB || r0 < -CLIP_LSB ||
                    r1 > CLIP_LSB || r1 < -CLIP_LSB ||
                    r2 > CLIP_LSB || r2 < -CLIP_LSB) {
                    clip++;
                }

                float ax = (float)r0 - s_zero[0];
                float ay = (float)r1 - s_zero[1];
                float az = (float)r2 - s_zero[2];
                float a2 = ax * ax + ay * ay + az * az;   /* 合成加速度平方 */
                acc_sq += a2;
                if (a2 > peak_lsb * peak_lsb) {
                    peak_lsb = sqrtf(a2);
                }
                n++;
                bad = 0u;
            } else {
                /* D2（2026-12-20）：连续读失败 → 立刻放弃本窗并走 window lost 重探，
                 * 不再跑满 500 次 × 20 ms 超时（~10 s）。
                 * D3（2026-12-20）：阈值 20 → 10（失败窗再短一半）。 */
                if (++bad >= 10u) {
                    printf("[MPU] %u consecutive read fails -> window lost (early)\r\n",
                           (unsigned)bad);
                    break;
                }
            }
            vTaskDelayUntil(&last, pdMS_TO_TICKS(SAMPLE_MS));
        }

        if (n > 0u) {
            float rms_lsb = sqrtf(acc_sq / (float)n);
            uint32_t rms_mg  = (uint32_t)(rms_lsb  * MG_PER_LSB + 0.5f);
            uint32_t peak_mg = (uint32_t)(peak_lsb * MG_PER_LSB + 0.5f);

            if (rms_mg  > VIB_MAX_MG) { rms_mg  = VIB_MAX_MG; }
            if (peak_mg > VIB_MAX_MG) { peak_mg = VIB_MAX_MG; }

            g_vib_rms  = (uint16_t)rms_mg;
            g_vib_peak = (uint16_t)peak_mg;

            /* 每窗口一行：N 用于判断采样是否被饿死（<300 即退化） */
            printf("VIB,%lu,%lu,%u\r\n",
                   (unsigned long)rms_mg, (unsigned long)peak_mg, (unsigned)n);

            if (clip > 0u) {
                printf("[MPU] WARN clip=%u/%u (range +-8g too small, RMS underestimated)\r\n",
                       (unsigned)clip, (unsigned)n);
            }
        } else {
            /* 整窗读失败 ⇒ 器件掉线，重新探测 */
            printf("[MPU] window lost, re-probe\r\n");
            s_present = 0u;
        }
    }
}
