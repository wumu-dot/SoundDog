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
#include "arm_math.h"       /* FEAT-A7-09: 512 点 rfft + arm_cos_f32（BSP include 惯例随 mel.h） */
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
 * ⚠️ 采样率推导（RM-MPU-6000A Rev4.0 §4.2/§4.3，2026-11-25 核对；2026-12-26 改 DLPF）：
 *    Sample Rate = Gyroscope Output Rate / (1 + SMPLRT_DIV)
 *    Gyro Output Rate = 8 kHz when DLPF_CFG = 0 or 7；1 kHz when DLPF_CFG = 1~6
 *    ⭐ FEAT-A7-09（2026-12-26 拍板：选① 保 500 Hz 轮询）：
 *      DLPF_CFG = 1 → Accel 带宽 184 Hz（< Nyquist 250，消混叠；原 260 Hz 作废）
 *      ，陀螺输出 8k→1k ⇒ SMPLRT_DIV = 1 → 1000/(1+1) = 500 Hz
 *    （加速度输出固定 1 kHz，RM p12；分频只为寄存器口径与读回自洽，不改变轮询节拍）
 *    ⛔ 若在 DLPF_CFG=1 下仍写 SMPLRT_DIV=15 → 陀螺 1k/16=62.5 Hz ≠ 500 */
#define REG_SMPLRT_DIV_VAL  0x01u            /* 1 kHz / (1+1) = 500 Hz（DLPF=1 后） */
#define REG_CONFIG_VAL      0x01u            /* DLPF_CFG=1 → Accel 184 Hz（消混叠） */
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

/* ---- 声振互补 P1（FEAT-A7-09，2026-12-26）----
 * 依据：《声振互补异常判别-方案-2026-12-26.md》§2.5/§3/§4（12-26 拍板：不合成总距离）
 * 每有效窗（n≥VIB_VALID_N）产 9 维特征 f[0..8]：
 *   f[0] RMS(mg)  f[1] peak(mg)  f[2] CF  f[3] 峭度 K  f[4..8] 5 带能量占比
 * 逐项阈值（任一命中=本窗异常）：RMS>μ+max(3σ,1.0μ)｜CF>4.0 且 RMS>μ+2σ｜
 *   任一频带>μb+max(6σb,0.5μb)｜K>10.0 且 RMS>μ+2σ
 *   （v3 12-26 实测定：RMS 阈底 0.2μ→1.0μ。放响声场把桌子抬到 rms 9 mg 越过 6.4 阈
 *     → V 常驻 1（V10 补2 的混杂）；2×基线≈10.7 mg 后放声不再命中，敲击 rms 19~111 不受影响）
 * 基线 = 标定完成后 30 个「非脉冲」有效窗的稳健统计（中位数 μ；σ=1.4826×MAD）
 *   —— v2（12-26 实测定）：均值/σ 会被 41~107 mg 脉冲窗毒化；脉冲窗（CF>4 或 K>10）不入基线
 *   —— σ_rms/μ_rms>0.3 判不稳→作废重来
 * 防抖：连续 3 窗命中→V=1；连续 10 窗不命中→V=0；丢窗 ≤3 s 保持，>3 s → V=unknown */
#define VIB_N_FEATURES      9u
#define VIB_BASE_WIN        30u
#define VIB_VALID_N         400u     /* 有效窗最少样本（80%×500）；不足按丢窗处理 */
#define VIB_HOLD_MS         3000u    /* 丢窗保持上限；超过 → V=unknown（不当作正常） */
#define VIB_CONFIRM_WINS    3u
#define VIB_RELEASE_WINS    10u
#define VIB_FFT_LEN         512u
#define VIB_BANDS           5u
#define VIB_CF_ABS          4.0f     /* 冲击型 CF 绝对阈 */
#define VIB_K_ABS           10.0f    /* 峭度绝对阈（12-26 v1→v2：4.5 在正常窗命中 14.5%，太敏） */
#define VIB_BAND_K          6.0f     /* 频带阈 = μb + max(6σb, 0.5μb)（v1 的 3σ/0.2μ 命中 28%） */
#define VIB_BAND_FLOOR      0.5f
#define VIB_RMS_FLOOR       1.0f     /* RMS 阈底 = max(3σ, 1.0μ)（v3：0.2μ 被放声抬到 9 mg 越过） */

/* 频带 bin 边界（Fs=500 Hz，N=512，Δf≈0.9766 Hz，k=0..256）：
 * 0–10 / 10–25 / 25–50 / 50–100 / 100–160 Hz（184 Hz 滤波后上限 160，原 160–250 作废） */
static const uint16_t s_band_lo[VIB_BANDS] = {0u, 11u, 26u, 52u, 103u};
static const uint16_t s_band_hi[VIB_BANDS] = {10u, 25u, 51u, 102u, 163u};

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

/* ---- FEAT-A7-09 振动特征 / 基线 / 判据状态（全静态：大数组不上 1KB 任务栈）---- */
typedef struct {
    float   f[VIB_N_FEATURES];   /* 本窗特征：rms(mg) peak(mg) CF K b0..b4 */
    uint8_t hit;                 /* VIB_HIT_* 位图 */
} vib_feat_t;

static float32_t s_win_mag[WIN_SAMPLES];    /* 500：去零偏合成加速度模长 |a|（LSB） */
static float32_t s_fft_in[VIB_FFT_LEN];     /* 512：去均值 + Hann(500) + 补零(12) */
static float32_t s_fft_out[VIB_FFT_LEN];    /* 512：rfft 打包输出（[0]=DC [1]=Nyq 2k/2k+1） */
static arm_rfft_fast_instance_f32 s_vib_rfft;
static uint8_t   s_vib_fft_ok = 0u;         /* 1=512 点实例已建（mel.c 独立实例，互不污染） */

static float     s_b_buf[VIB_BASE_WIN][VIB_N_FEATURES]; /* 基线 30 个非脉冲窗样本（稳健统计原料） */
static float     s_b_mu[VIB_N_FEATURES];   /* 稳健 μ = 中位数 */
static float     s_b_sd[VIB_N_FEATURES];   /* 稳健 σ = 1.4826×MAD */
static uint16_t  s_b_n = 0u;                /* 已累计基线有效窗数（0..30） */
static uint8_t   s_base_ready = 0u;         /* 1=基线建成（阈值有效） */

static float     s_thr_rms  = 1e9f;         /* μ+max(3σ, 1.0μ) */
static float     s_thr_rms2 = 1e9f;         /* μ+2σ（CF/K 冲击型随伴条件） */
static float     s_thr_band[VIB_BANDS];     /* 各带 μb+max(6σb, 0.5μb) */

static uint8_t   s_bad_streak  = 0u;        /* 连续命中窗数 */
static uint8_t   s_good_streak = 0u;        /* 连续未命中窗数 */
static uint8_t   s_v_state     = 0u;        /* 防抖后的 V：0/1 */
static uint8_t   s_v_hit_last  = 0u;        /* 最近有效窗的 hit */
static uint32_t  s_last_valid_ms = 0u;      /* 最近有效窗时刻（HAL tick） */

/* FEAT-A7-10（P2）：寄存器 9~12 运行期参数（不写 Flash，上电回默认） */
static uint16_t  s_vib_th_setting = 0u;     /* 0=自动（基线阈值）；>0=手动覆盖 RMS 阈（mg） */
static uint8_t   s_fusion_mode = 1u;        /* 0 仅声学 / 1 声振互证（默认） / 2 仅振动 */
static uint8_t   s_fuse_level = 0u;         /* 最近一次 calc_level 的 LV（reg 11） */
static volatile uint8_t s_rebase_req = 0u;  /* cmd=1 置位，vib 任务下一窗执行 vib_reset() */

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

    /* FEAT-A7-09: 512 点 rfft 实例（与 mel.c 各自独立；表在 flash，实例只存指针）。
     * 失败只关频带特征（CF/K/RMS 仍可用），不阻塞采集。 */
    if (s_vib_fft_ok == 0u) {
        if (arm_rfft_fast_init_f32(&s_vib_rfft, VIB_FFT_LEN) == ARM_MATH_SUCCESS) {
            s_vib_fft_ok = 1u;
        } else {
            printf("[MPU] VIB FFT init fail -> band features disabled\r\n");
        }
    }

    s_present = 1u;
    printf("[MPU] ok: WHO_AM_I=0x%02X  SMPLRT_DIV=%u (Fs=1k/%u=500Hz) DLPF=%u(184Hz) AFS=+-8g CLKSEL=PLL-Xgyro\r\n",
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
 * FEAT-A7-09 声振互补 P1：特征 / 基线 / 逐项阈值 / 防抖快照
 *   （依据《声振互补异常判别-方案-2026-12-26.md》§2.5/§3/§4，2026-12-26 拍板稿）
 * ================================================================ */
static void vib_reset(void)
{
    s_b_n = 0u;
    s_base_ready = 0u;
    s_bad_streak = 0u;
    s_good_streak = 0u;
    s_v_state = 0u;
    s_v_hit_last = 0u;
    s_last_valid_ms = 0u;
    s_thr_rms = 1e9f;
    s_thr_rms2 = 1e9f;
    for (uint32_t k = 0u; k < VIB_N_FEATURES; k++) {
        s_b_mu[k] = 0.0f;
        s_b_sd[k] = 0.0f;
        for (uint16_t i = 0u; i < VIB_BASE_WIN; i++) { s_b_buf[i][k] = 0.0f; }
    }
    for (uint32_t b = 0u; b < VIB_BANDS; b++) {
        s_thr_band[b] = 1e9f;
    }
}

/* 由 1 s 窗（n 个样，s_win_mag[0..n-1] = 去零偏合成模长 LSB）算 9 维特征。
 * CF/K 用同一模长序列（去窗内均值后）：K = m4/var²（高斯≈3；瑞利/chi3 幅值≈3.2~3.5）；
 * 频带 = 去均值 + Hann(n) + 补零 512 的 rfft 幅度平方和，占比分母 = 5 带合计（和=1）。 */
static void vib_features(uint16_t n, float rms_lsb, float peak_lsb, vib_feat_t *ft)
{
    float sum = 0.0f, var = 0.0f, m4 = 0.0f;

    for (uint16_t i = 0u; i < n; i++) { sum += s_win_mag[i]; }
    const float mean = sum / (float)n;

    for (uint16_t i = 0u; i < n; i++) {
        float d  = s_win_mag[i] - mean;
        float d2 = d * d;
        var += d2;
        m4  += d2 * d2;
    }
    var /= (float)n;
    m4  /= (float)n;

    ft->f[0] = rms_lsb * MG_PER_LSB;
    ft->f[1] = peak_lsb * MG_PER_LSB;
    ft->f[2] = (rms_lsb > 1e-6f) ? (peak_lsb / rms_lsb) : 0.0f;
    ft->f[3] = (var > 1e-6f) ? (m4 / (var * var)) : 3.0f;
    for (uint32_t b = 0u; b < VIB_BANDS; b++) { ft->f[4u + b] = 0.0f; }
    ft->hit = 0u;

    if (s_vib_fft_ok == 0u) { return; }

    {
        const float step = 6.2831853f / (float)(n - 1u);   /* Hann 周期 n-1 */
        for (uint16_t i = 0u; i < VIB_FFT_LEN; i++) {
            if (i < n) {
                float w = 0.5f - 0.5f * arm_cos_f32(step * (float)i);
                s_fft_in[i] = (s_win_mag[i] - mean) * w;
            } else {
                s_fft_in[i] = 0.0f;
            }
        }
        arm_rfft_fast_f32(&s_vib_rfft, s_fft_in, s_fft_out, 0u);

        float band_e[VIB_BANDS] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        /* 打包输出：out[0]=DC，out[1]=Nyquist，out[2k]/out[2k+1]=bin k 的 re/im（k=1..255） */
        for (uint16_t k = 0u; k <= (VIB_FFT_LEN / 2u); k++) {
            float re, im;
            if (k == 0u) {
                re = s_fft_out[0]; im = 0.0f;
            } else if (k == (VIB_FFT_LEN / 2u)) {
                re = s_fft_out[1]; im = 0.0f;
            } else {
                re = s_fft_out[2u * k];
                im = s_fft_out[2u * k + 1u];
            }
            float p = re * re + im * im;
            for (uint32_t b = 0u; b < VIB_BANDS; b++) {
                if ((k >= s_band_lo[b]) && (k <= s_band_hi[b])) { band_e[b] += p; break; }
            }
        }
        float tot = 0.0f;
        for (uint32_t b = 0u; b < VIB_BANDS; b++) { tot += band_e[b]; }
        if (tot > 1e-9f) {
            for (uint32_t b = 0u; b < VIB_BANDS; b++) { ft->f[4u + b] = band_e[b] / tot; }
        }
    }
}

/* 中位数（原地插入排序，n≤30）。栈：仅 2 个局部标量 */
static float vib_median_inplace(float *a, uint16_t n)
{
    for (uint16_t i = 1u; i < n; i++) {
        float key = a[i];
        int16_t j = (int16_t)i - 1;
        while ((j >= 0) && (a[j] > key)) { a[j + 1] = a[j]; j--; }
        a[j + 1] = key;
    }
    return ((n & 1u) != 0u) ? a[n / 2u]
                            : (0.5f * (a[n / 2u - 1u] + a[n / 2u]));
}

/* 基线累计（30 个非脉冲有效窗）→ 稳健 μ(中位)/σ(1.4826×MAD) → 阈值 → 打印 VBASE。
 * v2（12-26 实测定）：v1 用均值/σ 被 3 个 41~107 mg 脉冲窗毒化（μ_rms 6.07 vs 中位 7.0，
 * k_sd 2475）；且 CF>4 或 K>10 的窗多为冲击扰动 → 不入基线（丢弃后等下一个干净窗）。 */
static void vib_baseline_add(const vib_feat_t *ft)
{
    if ((ft->f[2] > VIB_CF_ABS) || (ft->f[3] > VIB_K_ABS)) { return; }  /* 脉冲窗不入基线 */

    for (uint32_t k = 0u; k < VIB_N_FEATURES; k++) {
        s_b_buf[s_b_n][k] = ft->f[k];
    }
    s_b_n++;
    if (s_b_n < VIB_BASE_WIN) { return; }

    {
        float mu[VIB_N_FEATURES], sd[VIB_N_FEATURES];
        float tmp[VIB_BASE_WIN];
        for (uint32_t k = 0u; k < VIB_N_FEATURES; k++) {
            for (uint16_t i = 0u; i < VIB_BASE_WIN; i++) { tmp[i] = s_b_buf[i][k]; }
            mu[k] = vib_median_inplace(tmp, VIB_BASE_WIN);
            for (uint16_t i = 0u; i < VIB_BASE_WIN; i++) {
                float d = s_b_buf[i][k] - mu[k];
                tmp[i] = (d < 0.0f) ? -d : d;
            }
            sd[k] = 1.4826f * vib_median_inplace(tmp, VIB_BASE_WIN);
        }
        if ((mu[0] <= 1.0f) || (sd[0] > 0.3f * mu[0])) {
            printf("[MPU] VBASE unstable: rms_mu=%ld rms_sd=%ld -> restart (keep still!)\r\n",
                   (long)(mu[0] * 100.0f), (long)(sd[0] * 100.0f));
            s_b_n = 0u;
            return;
        }
        for (uint32_t k = 0u; k < VIB_N_FEATURES; k++) {
            s_b_mu[k] = mu[k];
            s_b_sd[k] = sd[k];
        }
        {
            float fl = 3.0f * sd[0];
            if (fl < VIB_RMS_FLOOR * mu[0]) { fl = VIB_RMS_FLOOR * mu[0]; }
            s_thr_rms  = mu[0] + fl;
            s_thr_rms2 = mu[0] + 2.0f * sd[0];
        }
        for (uint32_t b = 0u; b < VIB_BANDS; b++) {
            float m = s_b_mu[4u + b];
            float fl = VIB_BAND_K * s_b_sd[4u + b];
            if (fl < VIB_BAND_FLOOR * m) { fl = VIB_BAND_FLOOR * m; }
            s_thr_band[b] = m + fl;
        }
        s_base_ready = 1u;
        s_bad_streak = 0u;
        s_good_streak = 0u;
        s_v_state = 0u;

        printf("VBASE,n=%u,rms_mu=%ld,rms_sd=%ld,rms_thr=%ld,rms_thr2=%ld,"
               "cf_mu=%ld,cf_sd=%ld,k_mu=%ld,k_sd=%ld,"
               "b0=%ld,b1=%ld,b2=%ld,b3=%ld,b4=%ld,"
               "bt0=%ld,bt1=%ld,bt2=%ld,bt3=%ld,bt4=%ld\r\n",
               (unsigned)VIB_BASE_WIN,
               (long)(s_b_mu[0] * 100.0f), (long)(s_b_sd[0] * 100.0f),
               (long)(s_thr_rms * 100.0f), (long)(s_thr_rms2 * 100.0f),
               (long)(s_b_mu[2] * 100.0f), (long)(s_b_sd[2] * 100.0f),
               (long)(s_b_mu[3] * 100.0f), (long)(s_b_sd[3] * 100.0f),
               (long)(s_b_mu[4] * 1000.0f), (long)(s_b_mu[5] * 1000.0f),
               (long)(s_b_mu[6] * 1000.0f), (long)(s_b_mu[7] * 1000.0f),
               (long)(s_b_mu[8] * 1000.0f),
               (long)(s_thr_band[0] * 1000.0f), (long)(s_thr_band[1] * 1000.0f),
               (long)(s_thr_band[2] * 1000.0f), (long)(s_thr_band[3] * 1000.0f),
               (long)(s_thr_band[4] * 1000.0f));
    }
}

/* 逐项阈值判据 + 防抖（3 窗确认 / 10 窗撤） */
static void vib_eval(const vib_feat_t *ft)
{
    uint8_t hit = 0u;
    const float rms_thr = (s_vib_th_setting != 0u) ? (float)s_vib_th_setting : s_thr_rms;

    if (ft->f[0] > rms_thr) { hit |= VIB_HIT_RMS; }
    if ((ft->f[2] > VIB_CF_ABS) && (ft->f[0] > s_thr_rms2)) { hit |= VIB_HIT_CF; }
    if (s_vib_fft_ok != 0u) {
        for (uint32_t b = 0u; b < VIB_BANDS; b++) {
            if (ft->f[4u + b] > s_thr_band[b]) { hit |= VIB_HIT_BAND; break; }
        }
    }
    /* v2：K 与 CF 同为冲击型 → 同样的随伴条件（12-26 实测：单看 K>4.5 命中 14.5% 正常窗） */
    if ((ft->f[3] > VIB_K_ABS) && (ft->f[0] > s_thr_rms2)) { hit |= VIB_HIT_K; }

    s_v_hit_last = hit;
    if (hit != 0u) {
        s_good_streak = 0u;
        if (s_bad_streak < 255u) { s_bad_streak++; }
        if (s_bad_streak >= VIB_CONFIRM_WINS) { s_v_state = 1u; }
    } else {
        s_bad_streak = 0u;
        if (s_good_streak < 255u) { s_good_streak++; }
        if (s_good_streak >= VIB_RELEASE_WINS) { s_v_state = 0u; }
    }
}

void mpu6050_get_fuse(vib_fuse_t *out)
{
    if (out == NULL) { return; }
    taskENTER_CRITICAL();
    {
        uint32_t age = HAL_GetTick() - s_last_valid_ms;
        if ((s_base_ready == 0u) || (age > VIB_HOLD_MS)) {
            out->v = VIB_V_UNKNOWN;      /* 基线未建成，或丢窗 >3 s（保持期已过） */
        } else {
            out->v = s_v_state;
        }
        out->hit        = s_v_hit_last;
        out->base_ready = s_base_ready;
        out->nbase      = (uint8_t)((s_b_n > 255u) ? 255u : s_b_n);
        out->miss_ms    = (age > 65000u) ? 65000u : (uint16_t)age;
    }
    taskEXIT_CRITICAL();
}

/* ---- FEAT-A7-10（P2）：vib_th / fusion_mode / alarm_level / rebaseline ---- */

void mpu6050_set_vib_th(uint16_t mg)
{
    if (mg > 2000u) { return; }
    s_vib_th_setting = mg;       /* 0=自动；>0=手动覆盖 RMS 阈值（仅 RMS 一条线） */
}

uint16_t mpu6050_get_vib_th(void)
{
    return s_vib_th_setting;
}

void mpu6050_set_fusion_mode(uint8_t mode)
{
    if (mode > 2u) { return; }
    s_fusion_mode = mode;
}

uint8_t mpu6050_get_fusion_mode(void)
{
    return s_fusion_mode;
}

uint8_t mpu6050_calc_level(int a_state, const vib_fuse_t *f)
{
    int vv;
    uint8_t lv;

    if (f == NULL) { return 0u; }
    vv = (f->v == VIB_V_UNKNOWN) ? -1 : (int)f->v;

    if (s_fusion_mode == 0u) {                 /* 仅声学：对照旧系统（A=1 → LV=2） */
        lv = (a_state != 0) ? 2u : 0u;
    } else if (s_fusion_mode == 2u) {          /* 仅振动：V=1 → LV=2 */
        lv = (vv == 1) ? 2u : 0u;
    } else {                                   /* 声振互证（默认） */
        if (vv < 0) {
            lv = (a_state != 0) ? 1u : 0u;     /* V=U：按仅声学，最多 L1 */
        } else if ((a_state != 0) && (vv == 1)) {
            lv = 2u;
        } else if ((a_state != 0) || (vv == 1)) {
            lv = 1u;
        } else {
            lv = 0u;
        }
    }
    s_fuse_level = lv;
    return lv;
}

uint8_t mpu6050_get_alarm_level(void)
{
    return s_fuse_level;
}

void mpu6050_request_rebaseline(void)
{
    s_rebase_req = 1u;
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

    /* FEAT-A7-09：重新标定=零点变了（换位置/换模块）⇒ 基线与判据状态一并作废重来 */
    vib_reset();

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
        /* FEAT-A7-10：cmd=1 请求重建振动基线（只清基线/阈值/防抖，不动零偏 s_zero） */
        if (s_rebase_req != 0u) {
            s_rebase_req = 0u;
            vib_reset();
            printf("[MPU] rebaseline requested -> vib_reset\r\n");
        }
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
                float mag = sqrtf(a2);                    /* FEAT-A7-09: 模长存入窗缓冲（FFT/K 用） */
                s_win_mag[n] = mag;
                acc_sq += a2;
                if (mag > peak_lsb) { peak_lsb = mag; }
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

            /* ---- FEAT-A7-09：有效窗（n≥400）→ 9 维特征 → 基线/逐项判据 → VIBF 行 ---- */
            if (n >= VIB_VALID_N) {
                vib_feat_t ft;
                vib_features(n, rms_lsb, peak_lsb, &ft);
                s_last_valid_ms = HAL_GetTick();

                if (s_base_ready == 0u) {
                    vib_baseline_add(&ft);          /* 前 30 个有效窗建基线（本阶段不判） */
                } else {
                    vib_eval(&ft);                  /* 逐项阈值 + 3 窗确认 / 10 窗撤 */
                }
                /* 特征行（~1 Hz；与 VIB 同任务同窗）：rms,peak,cf×100,k×100,
                 * b0..b4×1000（占比×1000，5 带和≈1000）,hit 位图 —— V10/V12 用 */
                printf("VIBF,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%u\r\n",
                       (long)(ft.f[0] + 0.5f), (long)(ft.f[1] + 0.5f),
                       (long)(ft.f[2] * 100.0f + 0.5f), (long)(ft.f[3] * 100.0f + 0.5f),
                       (long)(ft.f[4] * 1000.0f + 0.5f), (long)(ft.f[5] * 1000.0f + 0.5f),
                       (long)(ft.f[6] * 1000.0f + 0.5f), (long)(ft.f[7] * 1000.0f + 0.5f),
                       (long)(ft.f[8] * 1000.0f + 0.5f), (unsigned)s_v_hit_last);
            }
        } else {
            /* 整窗读失败 ⇒ 器件掉线，重新探测 */
            printf("[MPU] window lost, re-probe\r\n");
            s_present = 0u;
        }
    }
}
