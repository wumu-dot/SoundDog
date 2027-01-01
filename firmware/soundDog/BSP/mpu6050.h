/**
 * @file    mpu6050.h
 * @brief   MPU6050 振动通道（I2C2，PF1=SCL / PF0=SDA）—— 从站侧
 *
 * 规格来源：docs/features/FEAT-A7-05 §3.2（覆盖 FEAT-A7-04 的 ODR/DLPF）；
 *           FEAT-A7-09（2026-12-26，采样对齐 + 逐项阈值 + FUSE 只读快照）
 *   ODR      = 500 Hz   (DLPF_CFG=1 → 陀螺 1 kHz；SMPLRT_DIV 0x19 = 0x01 ⇒ 1k/(1+1)=500)
 *   DLPF     = 184 Hz   (CONFIG 0x1A = 0x01，< Nyquist 250 ⇒ 消混叠；原 260 Hz 作废)
 *   量程     = ±8 g     (ACCEL_CONFIG 0x1C = 0x10，4096 LSB/g)
 *   输出     = 去重力合成加速度 RMS / 峰值，单位 mg，写 Modbus 寄存器 7/8；
 *              另在本地串口输出 9 维特征（VIBF 行）与逐项阈值融合（FUSE 行）
 *
 * ⚠️ 能力边界（不得越界声称）：
 *   - 带宽上限 260 Hz（芯片天花板），**不做 ISO 分区对标**
 *   - 只做趋势量，**不做轴承故障诊断**（需 500 Hz~10 kHz + 包络解调）
 */
#ifndef MPU6050_H
#define MPU6050_H

#include <stdint.h>

#define MPU6050_ADDR        0x68u   /* AD0 接 GND；悬空则可能 0x69 */

/* 只读遥测（mg，0~5000），由 mpu6050.c 维护，modbus_app.c 只读 */
extern volatile uint16_t g_vib_rms;
extern volatile uint16_t g_vib_peak;

/* ---- 声振互补 P1（FEAT-A7-09）：融合只读快照 ---- */
#define VIB_V_UNKNOWN   2u      /* 基线未建成 / 丢窗 >3 s（按"仅声学"处理，⛔ 不得当作"振动正常"） */
#define VIB_HIT_RMS     0x01u   /* 能量型：RMS > μ + max(3σ, 1.0μ)（稳健 μ/σ：中位/MAD×1.4826；v3 阈底 2×基线） */
#define VIB_HIT_CF      0x02u   /* 冲击型：CF > 4.0 且 RMS > μ + 2σ */
#define VIB_HIT_BAND    0x04u   /* 结构型：任一频带占比 > μb + max(6σb, 0.5μb) */
#define VIB_HIT_K       0x08u   /* 峭度：K > 10.0 且 RMS > μ + 2σ（12-26 实测定：4.5 太敏） */

typedef struct {
    uint8_t  v;           /* 0=正常 1=异常 2=未知(VIB_V_UNKNOWN) */
    uint8_t  hit;         /* 最近有效窗命中位图 VIB_HIT_* */
    uint8_t  base_ready;  /* 1=基线已建立（30 个有效窗） */
    uint8_t  nbase;       /* 已累计基线窗数 */
    uint16_t miss_ms;     /* 距最近有效窗的毫秒数（封顶 65000） */
} vib_fuse_t;

/** @brief 取融合只读快照（任务上下文；内部短临界区）—— freertos.c 打印 FUSE 行用 */
void mpu6050_get_fuse(vib_fuse_t *out);

/**
 * @brief 初始化 I2C2 + MPU6050（含 WHO_AM_I 校验与唤醒/量程/DLPF 配置）
 * @return 0 成功；-1 失败（器件不在、ID 不符、I2C 错误）
 * @note  必须在任务上下文调用（内部用 vTaskDelay）
 */
int mpu6050_init(void);

/** @brief 器件是否在线（供上层判断数据有效性） */
int mpu6050_present(void);

/**
 * @brief 振动采集任务：500 Hz 采样，1 s 窗口结算 RMS/峰值并写全局量
 * @note  优先级 BelowNormal；init 失败会每 10 s 重试（支持后接线）
 */
void mpu6050_task(void *argument);

/* ---- FEAT-A7-10（P2）：寄存器 9~12 的运行期参数 / 等级 / 重标命令 ---- */
/** 设置振动 RMS 手动阈值（mg）；0 = 自动（按基线 μ+max(3σ,1μ)）。仅影响 RMS 线，CF/K/频带仍按基线 */
void mpu6050_set_vib_th(uint16_t mg);
/** 读回 vib_th 设定（0=自动） */
uint16_t mpu6050_get_vib_th(void);
/** 融合模式：0 仅声学 / 1 声振互证 / 2 仅振动（默认 1；越界忽略） */
void mpu6050_set_fusion_mode(uint8_t mode);
uint8_t mpu6050_get_fusion_mode(void);
/** 按当前 fusion_mode 计算融合等级 0/1/2，并缓存供 mpu6050_get_alarm_level() 读取；f 取自 mpu6050_get_fuse() */
uint8_t mpu6050_calc_level(int a_state, const vib_fuse_t *f);
/** 最近一次 mpu6050_calc_level() 的缓存值（寄存器 11） */
uint8_t mpu6050_get_alarm_level(void);
/** 请求重建振动基线：只置标志，由 mpu6050_task 下一窗开头执行 vib_reset()（不重置零偏） */
void mpu6050_request_rebaseline(void);

#endif /* MPU6050_H */
