/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * File Name          : freertos.c
  * Description        : Code for freertos applications
  ******************************************************************************
  * @attention
  *
  * Copyright (c) 2026 STMicroelectronics.
  * All rights reserved.
  *
  * This software is licensed under terms that can be found in the LICENSE file
  * in the root directory of this software component.
  * If no LICENSE file comes with this software, it is provided AS-IS.
  *
  ******************************************************************************
  */
/* USER CODE END Header */

/* Includes ------------------------------------------------------------------*/
#include "FreeRTOS.h"
#include "task.h"
#include "portable.h"     /* 取证打印：xPortGetFreeHeapSize()（P2-收帧栈 512→1024 堆预算可观测） */
#include "main.h"
#include "cmsis_os.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */
#include "audio_pipe.h"        /* A2-02: frame_msg_t + audio_queue_get() */
#include "spectrum.h"        /* A2-02: spec_process + 峰值/噪声底 getter */
#include "oled_drv.h"        /* A2-03: OLED_DrawSpectrum + 错误计数 */
#include "sht30.h"           /* A7-01: SHT30 温湿度（I2C3）轮询任务 */
#include "mpu6050.h"         /* A7-04: MPU6050 振动（I2C2）500 Hz 采集任务 */
#include "usart.h"           /* A2-04: huart1（BANDS 行直接 Transmit） */
#include "mfcc.h"            /* A3-01: 预加重+分帧+汉明窗旁路 */
#include "mel.h"             /* A3-02: Mel 滤波器组（512 rfft + 32 维能量） */
#include "mfcc_dct.h"        /* A3-03: Log 能量 + DCT-II（32 维 Mel → 13 维 MFCC） */
#include "dist.h"            /* A4-02: 距离实时比对（13 维 MFCC → d_min） */
#include "debounce.h"        /* A4-03: 连续帧防抖判决状态机（双轨判据） */
#include "param.h"           /* A4-04: 参数范围宏 + param_apply 声明（Modbus 迁移后仍为校验单一源） */
#include "mb.h"              /* A4-04 Modbus: eMBInit/eMBEnable/eMBPoll */
#include "modbus_app.h"      /* A4-04 Modbus: 从站寄存器回调所在模块 */
#include "iwdg_drv.h"        /* A7-02: 独立喂狗任务 IWDG_DRV_Init/Refresh（仅任务上下文） */
#include <string.h>
#include <stdio.h>
#include <stdbool.h>
/* 评审 M-2：两模块帧长编译期耦合检查（A3-01 改帧长时即刻暴露，防静默错位） */
_Static_assert(MEL_FRAME_IN == MFCC_FRAME_LEN,
               "mel input frame must equal mfcc frame length");
/* A4-02 同款耦合检查：特征维度 = 模版维度（D 改动即刻暴露） */
_Static_assert(MODEL_NORMAL_D == MFCC_DCT_OUT,
               "model dim must equal mfcc output dim");
/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN PTD */

/* USER CODE END PTD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */

/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/
/* USER CODE BEGIN PM */

/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/
/* USER CODE BEGIN Variables */
/* FEAT-A2-02: 频谱任务（消费音频帧队列 → 256 点 FFT → 峰值打印）
 * 独立任务而非塞进 defaultTask：栈独立可控（printf + DSP 余量），
 * defaultTask 保持 CubeMX 原样（512B 栈放不下打印路径）。 */
static osThreadId_t specTaskHandle;
static const osThreadAttr_t specTask_attributes = {
  .name = "specTask",
  .stack_size = 512 * 4,              /* 2KB；大数组走静态，栈只留调用开销 */
  .priority = (osPriority_t) osPriorityNormal,
};

/* FEAT-A2-03: 显示任务（PROJECT_PLAN §5.1：Normal / 4096B / 200ms 周期）
 * 数据流：spec_display_get 临界区拷贝 32 频带 → OLED_DrawSpectrum 页式刷新。
 * 不碰 USART1（串口单写者）/ 不碰 FFT（fft_run 单消费者）。 */
static osThreadId_t displayTaskHandle;
static const osThreadAttr_t displayTask_attributes = {
  .name = "displayTask",
  .stack_size = 1024 * 4,             /* 4096B（PROJECT_PLAN 规格） */
  .priority = (osPriority_t) osPriorityNormal,
};

/* FEAT-A4-04 Modbus：Modbus 从站轮询任务（RS485 USART3，替代原 0xA5 paramTask）
 * 职责：eMBInit(RTU) → eMBEnable → 循环 eMBPoll（协议栈解析+应答）。
 * 寄存器读写由 modbus_app.c 回调处理（经 param_apply 校验生效→debounce）。
 * Normal 优先级；栈预算 ~1KB（eMBPoll 调用链 + printf 行缓冲静态，栈只留调用开销）。
 * 空闲时 eMBPoll 在 portevent 等待库事件（osEventFlagsWait）→ 不占 CPU（同 paramTask 预警⑥）。 */
static osThreadId_t modbusSlaveTaskHandle;
static const osThreadAttr_t modbusSlaveTask_attributes = {
  .name = "mbSlave",
  .stack_size = 256 * 4,              /* 1KB */
  .priority = (osPriority_t) osPriorityNormal,
};

/* A7-02：独立看门狗喂狗任务（IWDG 超时 1s，喂狗周期 200ms → 留 >30% 余量）
 * 优先级取 osPriorityAboveNormal（≥ 音频 task 的 Normal），防被饿死长期抢占；
 * 栈 1KB（HAL_IWDG_Refresh 调用链开销极小）。仅本任务喂狗，ISR 严禁喂。 */
static osThreadId_t wdtTaskHandle;
static const osThreadAttr_t wdtTask_attributes = {
  .name = "wdt",
  .stack_size = 256 * 4,              /* 1KB */
  .priority = (osPriority_t) osPriorityAboveNormal,
};
/* A7-01：SHT30 温湿度轮询任务
 * ⚠️ 独立任务（不在 Modbus 回调内），内部含 vTaskDelay 等测量完成，
 *    不阻塞协议栈（守 P0-3：临界区之外不新增 Modbus 锁嵌套）。
 * 栈 512B：仅 HAL I2C 阻塞调用 + 一个 6B 接收缓冲，深度很浅。 */
static osThreadId_t sht30TaskHandle;
static const osThreadAttr_t sht30Task_attributes = {
  .name = "sht30",
  .stack_size = 512 * 4,              /* 2KB（HAL I2C 调用链留余量） */
  .priority = (osPriority_t) osPriorityBelowNormal,
};

/* A7-04 振动采集任务
 * 栈 1024B：HAL I2C 阻塞调用 + 6B 接收缓冲，无嵌套调用，深度浅。
 * 优先级 BelowNormal（与 sht30 同级）：500 Hz 采样会被 Normal 任务抢占，
 *   实际样本数 N 由任务自行打印；N 显著 <500 说明被饿死（见 mpu6050.c 注释）。 */
static osThreadId_t mpuTaskHandle;
static const osThreadAttr_t mpuTask_attributes = {
  .name = "vib",
  .stack_size = 2048,                 /* 2KB（FEAT-A7-09：+512 点 FFT/特征/VIBF 打印余量；原 1KB） */
  .priority = (osPriority_t) osPriorityBelowNormal,
};
/* USER CODE END Variables */
/* Definitions for defaultTask */
osThreadId_t defaultTaskHandle;
const osThreadAttr_t defaultTask_attributes = {
  .name = "defaultTask",
  .stack_size = 128 * 4,
  .priority = (osPriority_t) osPriorityNormal,
};

/* Private function prototypes -----------------------------------------------*/
/* USER CODE BEGIN FunctionPrototypes */
static void SpecTask(void *argument);
static void DisplayTask(void *argument);
static void MBSlavePollTask(void *argument);
static void WDTPollTask(void *argument);   /* A7-02: 独立喂狗任务 */
/* A3-02 帧率口径修正：mfcc 出帧回调（specTask 上下文，逐帧 Mel 消费） */
static void mel_frame_cb(const float32_t *frame400);
/* A4-04: 参数校验生效（modbus_app.c 经 Modbus 寄存器写路径调用；实现见明细） */
bool param_apply(uint8_t pid, uint16_t value);
/* USER CODE END FunctionPrototypes */

void StartDefaultTask(void *argument);

void MX_FREERTOS_Init(void); /* (MISRA C 2004 rule 8.1) */

/**
  * @brief  FreeRTOS initialization
  * @param  None
  * @retval None
  */
void MX_FREERTOS_Init(void) {
  /* USER CODE BEGIN Init */

  /* USER CODE END Init */

  /* USER CODE BEGIN RTOS_MUTEX */
  /* add mutexes, ... */
  /* USER CODE END RTOS_MUTEX */

  /* USER CODE BEGIN RTOS_SEMAPHORES */
  /* add semaphores, ... */
  /* USER CODE END RTOS_SEMAPHORES */

  /* USER CODE BEGIN RTOS_TIMERS */
  /* start timers, add new ones, ... */
  /* USER CODE END RTOS_TIMERS */

  /* USER CODE BEGIN RTOS_QUEUES */
  /* add queues, ... */
  /* USER CODE END RTOS_QUEUES */

  /* Create the thread(s) */
  /* creation of defaultTask */
  defaultTaskHandle = osThreadNew(StartDefaultTask, NULL, &defaultTask_attributes);

  /* USER CODE BEGIN RTOS_THREADS */
  /* add threads, ... */
  /* FEAT-A2-02: 频谱消费任务（audio_frame_cb 生产 → 队列 → 本任务 FFT） */
  specTaskHandle = osThreadNew(SpecTask, NULL, &specTask_attributes);
  /* FEAT-A2-03: OLED 显示任务（200ms 周期取快照刷新） */
  displayTaskHandle = osThreadNew(DisplayTask, NULL, &displayTask_attributes);
  /* FEAT-A4-04 Modbus: 从站轮询任务（RS485 USART3，替代原 0xA5 paramTask）；
   * eMBInit/eMBEnable 在任务内惰性执行，确保在 osKernelRunning 后调用
   * （porttimer/portevent 用 osTimerNew/osEventFlagsNew，需 RTOS 上下文）。 */
  modbusSlaveTaskHandle = osThreadNew(MBSlavePollTask, NULL, &modbusSlaveTask_attributes);
  /* A7-02：独立喂狗任务（任务上下文调 IWDG_DRV_Init 惰性启动 + 周期 Refresh） */
  wdtTaskHandle = osThreadNew(WDTPollTask, NULL, &wdtTask_attributes);
  /* A7-01：SHT30 温湿度任务（I2C3 PA8/PC9，2 s 周期刷新 g_temp_x10/g_humi_x10）
   * 惰性 init：任务首次循环内 sht30_init()，避免 osKernelRunning 前调 HAL_I2C_Init。
   * ⚠️【2026-10-25 曾临时禁用】烧入后从站进入复位循环（OLED 反复播放开机动画、
   *    红灯不亮）⇒ 首要嫌疑即本任务，先禁用把主线让出来，根因当时未查实。
   * 🔴【2026-10-28 重新启用】按用户指示去注释。启用前的静态核查结论：
   *    ① R20 引脚：PA8/PC9 仅出现在 Src/gpio.c 的"未用引脚置模拟态"列表，
   *       无其他外设占用，sht30_gpio_i2c3_init() 后置重配为 AF4 安全；
   *    ② HAL_I2C_MspInit(Src/i2c.c:33) 只处理 I2C1，I2C3 由驱动自备时钟/引脚，
   *       与该文件注释一致，不存在"以为会被初始化其实没有"的缺口；
   *    ③ wdt 任务优先级 AboveNormal 高于本任务 BelowNormal ⇒
   *       HAL_I2C 忙等不会饿死喂狗（IWDG 1 s 超时可排除为复位主因）。
   *    ⇒ 若启用后仍复位，优先查 sht30_init() 返回值与 I2C3 实际波形，
   *      不要直接下"任务不能用"的结论。 */
  sht30TaskHandle = osThreadNew(sht30_task, NULL, &sht30Task_attributes);
  (void)sht30TaskHandle;

  /* A7-04 振动：I2C2（PF1/PF0）独立总线，500 Hz 采样，1 s 窗口结算 RMS/峰值。
   * init 失败不阻塞启动——任务内每 10 s 重试，支持后接线。 */
  mpuTaskHandle = osThreadNew(mpu6050_task, NULL, &mpuTask_attributes);
  (void)mpuTaskHandle;
  /* USER CODE END RTOS_THREADS */

  /* USER CODE BEGIN RTOS_EVENTS */
  /* add events, ... */
  /* USER CODE END RTOS_EVENTS */

}

/* USER CODE BEGIN Header_StartDefaultTask */
/**
  * @brief  Function implementing the defaultTask thread.
  * @param  argument: Not used
  * @retval None
  */
/* USER CODE END Header_StartDefaultTask */
void StartDefaultTask(void *argument)
{
  /* USER CODE BEGIN StartDefaultTask */
  /* Infinite loop */
  for(;;)
  {
    osDelay(1);
  }
  /* USER CODE END StartDefaultTask */
}

/* Private application code --------------------------------------------------*/
/* USER CODE BEGIN Application */
/* A1 回归输出：每 31 帧 max 统计（int32 累加，修复 -32768 负峰溢出）。
 * 2026-08-29 从 ISR 回调移入本任务——运行期串口唯一写入者，消除交错 */
static void frame_max_stat(uint32_t n_frames, const frame_msg_t *m)
{
  if ((n_frames % 31u) != 0u) { return; }
  int32_t max_val = 0;
  for (int i = 0; i < (int)I2S_PCM_PER_FRAME; i++) {
    int32_t v = m->pcm[i];
    if (v > 0 && v > max_val)        { max_val = v; }
    else if (v < 0 && (-v > max_val)) { max_val = -v; }
  }
  printf("[%lu] max=%ld\r\n", (unsigned long)m->frame_index, (long)max_val);
}

/* ---- A3-02 帧率口径修正：mfcc 出帧回调（specTask 上下文） ----
 * 逐帧 Mel 消费（100 帧/s 规整 10ms 网格）。mel_process 内部立即
 * 拷贝输入帧（坑 7），帧数据下帧覆盖无残留风险。 */
static float32_t s_mel_vals[MEL_NB_BANDS];  /* Mel 能量（文件级静态：回调+MEL 行共用） */
static bool      s_mel_ok = true;           /* mel_init 成功门控（评审 M-1：失败跳过 MEL 行） */
static float32_t s_mfcc13[MFCC_DCT_OUT];    /* A3-03: 13 维 MFCC（回调串接+MFCC13 行共用） */
static float32_t s_dmin = 0.0f;             /* A4-02: d_min（回调串接+DMIN 行共用） */
static float32_t s_dmin_peak = 0.0f;        /* A4-02: 1s 窗内 100 帧 d_min 峰值（打印后清零） */
static int s_prev_alarm = -1;               /* A4-03: 待打印事件状态（-1=无事件；0=解除；1=报警） */
static int s_alarm_src = 0;                 /* A4-03: 事件来源（DB_SRC_*：解除=0/轨1=1/轨2=2） */
static uint16_t s_alarm_count = 0u;         /* A4-03: 事件触发/解除帧数（AC-01/AC-02 记录值） */

/* ---- FEAT-A7-06 S2：对比基线评测旁挂（只读，不参与判决） ----
 * 快照由 SpecTask 每窗刷新，EVAL 行由 mel_frame_cb 每 10 帧输出（10 Hz）。
 * 同一任务上下文（mfcc_feed 在 SpecTask 内同步回调），无并发问题。 */
static int          s_alarm_state   = 0;     /* 防抖当前状态（0=正常 1=报警） */
static float32_t    s_pcm_rms       = 0.0f;  /* E1 特征：原始 PCM 均方根（LSB） */
static float32_t    s_pcm_peak      = 0.0f;  /* E1 特征：窗内 PCM 绝对峰值（LSB） */
static uint32_t     s_band_sum      = 0u;    /* E2 特征：32 频带能量和 */
static uint32_t     s_band_argmax   = 0u;    /* E2 特征：能量最大带号 */
static uint32_t     s_eval_cnt      = 0u;    /* EVAL 节拍（10 帧 = 10 Hz） */
static char         s_eval_line[80];         /* EVAL 行静态缓冲（~55B 最长） */

/* ---- FEAT-A7-06 §14：噪声底与残差（**提示级**，不参与报警判决） ----
 * 每频带维护「1 s 块最小值 + 每秒 2% 上升泄漏」的噪声底；残差比 = Σ带/Σ底。
 * 只给 ALARM on 行追加 conf/res 提示字段；⛔ 不改 debounce 判决、不改 Modbus 寄存器。 */
#define RES_PSEUDO_CNT  32.0f   /* 伪计数：BANDS 是 1 LSB 量化，底噪为 0 的频带直接相除会爆表 */
#define RES_CONFIRM_TH  4.0f    /* 确认阈值（离线标定：活动 35→1 次/h，安静 1→1） */
static float32_t s_res_floor[SPEC_BANDS];   /* 每带噪声底 */
static float32_t s_res_min[SPEC_BANDS];     /* 当前 1 s 块的带最小 */
static uint32_t  s_res_block_ms = 0u;       /* 块结算时刻 */
static uint8_t   s_res_valid    = 0u;       /* 上电首个窗口初始化 */
static float32_t s_res_ratio    = 1.0f;     /* 最近一窗的全带残差比 */
static float32_t s_res_at_alarm = 0.0f;     /* 报警触发沿的残差比（打印用） */
static uint8_t   s_res_confirmed = 0u;      /* 本次报警是否被残差确认（1=确认 0=疑似） */

static void residual_update(const uint32_t *bands, uint32_t now_ms)
{
  float32_t sum_b = 0.0f, sum_f = 0.0f;

  if (!s_res_valid) {
    for (uint32_t b = 0u; b < SPEC_BANDS; b++) {
      s_res_floor[b] = (bands[b] > 0u) ? (float32_t)bands[b] : 1.0f;
      s_res_min[b]   = (float32_t)bands[b];
    }
    s_res_block_ms = now_ms;
    s_res_valid = 1u;
  } else {
    for (uint32_t b = 0u; b < SPEC_BANDS; b++) {
      float32_t v = (float32_t)bands[b];
      if (v < s_res_min[b]) { s_res_min[b] = v; }
    }
    if ((uint32_t)(now_ms - s_res_block_ms) >= 1000u) {
      for (uint32_t b = 0u; b < SPEC_BANDS; b++) {
        float32_t cap = s_res_floor[b] * 1.02f;   /* 慢升：持续故障约 1 min 后被吸收 */
        float32_t f   = s_res_min[b];
        s_res_floor[b] = (f < cap) ? f : cap;
        if (s_res_floor[b] < 1.0f) { s_res_floor[b] = 1.0f; }
        s_res_min[b] = (float32_t)bands[b];
      }
      s_res_block_ms = now_ms;
    }
  }

  for (uint32_t b = 0u; b < SPEC_BANDS; b++) {
    sum_b += (float32_t)bands[b];
    sum_f += s_res_floor[b];
  }
  s_res_ratio = (sum_b + RES_PSEUDO_CNT) / (sum_f + RES_PSEUDO_CNT);
}

static void mel_frame_cb(const float32_t *frame400)
{
  (void)mel_process(frame400, s_mel_vals);
  /* A3-03: Mel → Log+DCT 串接（同回调上下文逐帧，100 帧/s 规整 10ms 网格）。
   * 纯函数无 init 门控；本回调仅在 mel_init 成功（s_mel_ok）时注册——
   * 失败时不注册 → mfcc_dct_process 不执行，MFCC13 行由打印块
   * s_mel_ok 门控同步禁用（评审 M-1：避免打印误导性全 0 行）。 */
  (void)mfcc_dct_process(s_mel_vals, s_mfcc13);
  /* A4-02: 13 维 MFCC → d_min（逐帧，同网格；坑 7：同挂 s_mel_ok 门控链） */
  (void)dist_process(s_mfcc13, &s_dmin);
  /* A4-02 阶段4 诊断增强（R30 偏差登记）：1s 窗峰值统计——
   * 快照 d= 漏帧级瞬态，峰值 m= 覆盖 100 帧/s 内尖峰（AC-02 判别口径 + A4-03 阈值输入） */
  if (s_dmin > s_dmin_peak) {
    s_dmin_peak = s_dmin;
  }
  /* A4-03: 连续帧防抖判决（双轨：连续 30 帧 | 滑窗 30/100 帧 → 报警；连续 60 帧正常 → 解除）
   * 同回调逐帧喂入（全帧无抽稀，坑 9 判据）；沿跳变置 s_prev_alarm（含来源/帧数），
   * SpecTask 打印 ALARM 事件（坑 1：事件即时打印不走 1s 节流）。 */
  {
    int changed = 0, state = 0, src = 0;
    uint16_t cnt = 0u;
    debounce_param_t dparam = debounce_get_param();   /* 副本（并发安全，项3） */
    int r = debounce_process(s_dmin > dparam.threshold, &changed, &state, &src, &cnt);
    (void)r;
    if (changed) {
      s_prev_alarm = state;   /* 0=解除/1=报警（打印块沿检测用） */
      s_alarm_src = src;      /* 事件来源（诊断/评审） */
      s_alarm_count = cnt;    /* 触发/解除帧数（AC-01/AC-02 记录值） */
      if (state) {            /* A7-06 §14：只在报警触发沿抓残差（提示级，不改判决） */
        s_res_at_alarm  = s_res_ratio;
        s_res_confirmed = (s_res_ratio > RES_CONFIRM_TH) ? 1u : 0u;
      }
    }
    s_alarm_state = state;    /* A7-06: 每帧同步当前判决状态（EVAL 行输出用） */
  }

  /* ---- FEAT-A7-06 S2: EVAL 行（每 10 个 MFCC 帧 = 10 Hz，只读旁挂）----
   * 字段：t=ms, d=×100, th=×100, rms=×100(PCM LSB), pk=×100,
   *       bs=32 频带能量和, ba=最大带号, lv=0/1（防抖状态）,
   *       res=×100（§14 噪声底残差比，只读旁挂；旧脚本按 len>=9 + 固定下标，追加兼容）
   * ⛔ 不参与任何判决；PC 侧 scripts/eval_baselines.py 解析（§5/S1）。
   * 10 Hz 而非 100 Hz：115200 已被 SPEC/BANDS 占用，秒级 TD 统计足够。 */
  if (++s_eval_cnt >= 10u) {
    s_eval_cnt = 0u;
    debounce_param_t ep = debounce_get_param();      /* 副本（并发安全，同项3） */
    int32_t len = snprintf(s_eval_line, sizeof(s_eval_line),
                           "EVAL,%lu,%ld,%ld,%ld,%ld,%lu,%lu,%d,%ld\r\n",
                           (unsigned long)HAL_GetTick(),
                           (long)(s_dmin * 100.0f),
                           (long)(ep.threshold * 100.0f),
                           (long)(s_pcm_rms * 100.0f),
                           (long)(s_pcm_peak * 100.0f),
                           (unsigned long)s_band_sum,
                           (unsigned long)s_band_argmax,
                           s_alarm_state,
                           (long)(s_res_ratio * 100.0f));   /* A7-06 §14：第 10 字段=残差比 */
    if (len > 0 && (size_t)len < sizeof(s_eval_line)) {
      (void)HAL_UART_Transmit(&huart1, (uint8_t *)s_eval_line,
                              (uint16_t)len, 100u);
    }
  }
}

/* ---- FEAT-A4-04: 帧解析生效回调（param.c 调用） ----
 * 职责（§1.4b 边界）：范围校验（越界拒绝保留旧值）+ 组装 debounce_param_t → debounce_set_params。
 * 范围定义 §1.4a 表 + PARAM_* 宏（禁止自造）：
 *   TH=0x01：1.0~20.0（×100 定点，100~2000） | 触发/解除/窗内=1~100 | 滑窗=固定100拒改
 * 返回值：true=生效，false=越界拒绝（param.c 据此计 PARAM_RX_DROP_OR）。
 * 说明：只读 debounce 现值、改单字段后整组 set——默认值语义与 A4-03 完全一致。 */
bool param_apply(uint8_t pid, uint16_t value)
{
  /* FEAT-A7-10（P2）：9/10/12 号寄存器的新参数不进 debounce，直接转 mpu6050 */
  switch (pid) {
    case PARAM_ID_VIB_TH:
      if (value > PARAM_VIB_TH_MAX) { return false; }
      mpu6050_set_vib_th(value);
      return true;
    case PARAM_ID_FUSION_MODE:
      if (value < PARAM_FUSION_MODE_MIN || value > PARAM_FUSION_MODE_MAX) { return false; }
      mpu6050_set_fusion_mode((uint8_t)value);
      return true;
    case PARAM_ID_CMD:
      if ((value != PARAM_CMD_NONE) && (value != PARAM_CMD_REBASE)) { return false; }
      if (value == PARAM_CMD_REBASE) { mpu6050_request_rebaseline(); }
      return true;
    default:
      break;
  }

  /* 读当前运行期值（副本，并发安全；单一数据源，float 阈值 + uint16 帧数） */
  debounce_param_t p = debounce_get_param();

  bool ok = true;
  switch (pid) {
    case PARAM_ID_TH:   /* 阈值 ×100 定点，范围 100~2000 */
      if (value < PARAM_TH_MIN_x100 || value > PARAM_TH_MAX_x100) {
        ok = false;
      } else {
        p.threshold = (float)value / 100.0f;
      }
      break;
    case PARAM_ID_ALARM_CNT:
      if (value < PARAM_FRAME_MIN || value > PARAM_FRAME_MAX) {
        ok = false;
      } else {
        p.consec_anom_alarm = value;
      }
      break;
    case PARAM_ID_RELEASE_CNT:
      if (value < PARAM_FRAME_MIN || value > PARAM_FRAME_MAX) {
        ok = false;
      } else {
        p.consec_norm_release = value;
      }
      break;
    case PARAM_ID_WIN_LEN:  /* 滑窗固定 100，拒改（须严格等于固定值才算合法） */
      if (value != PARAM_WIN_LEN_FIX) {
        ok = false;         /* 拒改（影响①：位图容量耦合越界） */
      }
      /* p.win_len 不入结构体（宏固定）；等于 100 时视为合法但无变化 */
      break;
    case PARAM_ID_WIN_ANOM:
      if (value < PARAM_FRAME_MIN || value > PARAM_FRAME_MAX) {
        ok = false;
      } else {
        p.win_anom_cnt = value;
      }
      break;
    default:
      ok = false;           /* 未知参数 ID → 拒绝 */
      break;
  }

  if (ok) {
    debounce_set_params(&p);
  }
  return ok;
}

/* ---- FEAT-A4-04 Modbus：从站轮询任务（替代原 0xA5 paramTask + A5-01 回环） ----
 * 数据流：PC(Modbus Master)→RS485→USART3 中断收帧→portserial 收帧线程→协议栈
 *         →eMBPoll 本任务→modbus_app.c 寄存器回调→param_apply→debounce_set_params。
 * 说明：
 *   - eMBInit/eMBEnable 在本任务内惰性执行（osKernelRunning 后，porttimer/portevent
 *     用 osTimerNew/osEventFlagsNew 需 RTOS 上下文）；
 *   - 从站地址 0x01、USART3、115200-8N1（MB_PAR_NONE）——与 A4-04 原 0xA5 参数帧传送一致；
 *   - eMBPoll 无请求时阻塞在 portevent（osEventFlagsWait）→ 空闲不占 CPU；
 *   - A5-01 回环自测已废弃：其目的（验证 USART3 通路）由本 Modbus 从站的
 *     实际「收发—应答」取代（PC 回读/写入寄存器即链路证据，见 FEAT-A4-04 迁移定稿）。 */
static void MBSlavePollTask(void *argument)
{
  (void)argument;

  if (eMBInit(MB_RTU, 0x01u, 3u, 115200UL, MB_PAR_NONE) != MB_ENOERR) {
    printf("mbSlave: eMBInit failed\r\n");
    for (;;) { osDelay(1000); }
  }
  if (eMBEnable() != MB_ENOERR) {
    printf("mbSlave: eMBEnable failed\r\n");
    for (;;) { osDelay(1000); }
  }
  printf("Modbus slave enabled on USART3 addr=0x01 115200-8N1\r\n");

  for (;;) {
    (void)eMBPoll();
    osDelay(1);
  }
}

/* ---- FEAT-A2-02: 频谱消费任务 ----
 * 架构参考（R27）：
 *   - github.com/Ahmed-Marnissi/Audio_PDM：DMA 回调入队 → FFT 任务消费
 *   - gist davidnoronha1/mpmc.cpp：收满 256 点再统一加窗+FFT
 * 帧节拍 8ms（128 样本 @16kHz），两帧拼 16ms 窗口；处理 ~1ms @168MHz。 */
static void SpecTask(void *argument)
{
  (void)argument;

  QueueHandle_t q = audio_queue_get();

  /* 静态大缓冲：避免压爆任务栈（2KB 栈只留调用/printf 开销） */
  static frame_msg_t msg;
  static int16_t     pcm256[SPEC_WINDOW];
  static uint32_t    bands[SPEC_BANDS];
  /* P1-1（审查缺陷）修复：失配第二帧挂起为下一窗首帧。
   * 原实现：第二帧连不上首帧时 `continue` 直接丢掉该帧，下一轮从头再取两帧 →
   * 每丢一次实际损失 2 帧（不是注释声称的 1 帧），且跳过了 spec_process/mfcc_feed，
   * 使 MFCC 判决流（mel_frame_cb→dist_process→debounce_process）整窗停摆。
   * 修复：把失配的第二帧存入 s_pend_frame 挂起，下一窗以它为第一帧拼接。
   * 取舍（审查官 §8.3-B 定稿）：本窗废弃→停摆仍 1 窗（被废弃窗不走 spec/mfcc，
   * 与当前一致），但每丢一次只损失 1 帧（2→1）；不采用"硬拼失配帧"的相位跳变方案
   * （二者不可兼得）。验收判据：连续丢帧下 MFCC 平均帧率仍 100 帧/s，n_frames 不跳号。 */
  static frame_msg_t  s_pend_frame;
  static bool         s_pend_has = false;
  static char        bands_line[256];   /* A2-04 BANDS 行缓冲（静态，~224B 最长） */
  TickType_t         t_bands_last = 0u; /* A2-04 节流基准（tick 差值门控） */
  TickType_t         t_mfcc_last = 0u; /* A3-01 MFCC 行节流基准（1s） */
  TickType_t         t_mel_last  = 0u; /* A3-02 MEL 行节流基准（1s） */
  static char        mel_line[320];    /* A3-02: MEL 行缓冲（32×~8B 最长 ~270B） */
  TickType_t         t_dct_last  = 0u; /* A3-03 MFCC13 行节流基准（1s） */
  static char        dct_line[128];    /* A3-03: MFCC13 行缓冲（13×~7B 最长 ~90B） */
  TickType_t         t_dmin_last = 0u; /* A4-02 DMIN 行节流基准（1s） */
  static char        dmin_line[32];    /* A4-02: DMIN 行缓冲（~12B 最长） */

  if (q == NULL) {
    printf("specTask: audio queue NULL, halt\r\n");
    for (;;) { osDelay(1000); }
  }

  uint32_t n_frames = 0u;    /* 已收帧数（max 统计节拍，A1 回归 AC-02） */
  uint32_t n_proc = 0u;      /* 已处理窗口数（SPEC 打印节拍） */
  uint32_t idx1 = 0u;        /* 本窗首帧 index（丢帧校验，评审 Important#1） */
  uint32_t oled_last_err = 0u;  /* OLED 错误打印改道（评审 Important#2）见下 */

  /* 拼窗前提：SPEC_WINDOW 必须恰为两帧之和，否则 memcpy 错位（评审 Minor#7） */
  _Static_assert(SPEC_WINDOW == (2u * I2S_PCM_PER_FRAME),
                 "SPEC_WINDOW must equal 2 x I2S_PCM_PER_FRAME");

  /* A3-01: 汉明窗表生成（arm_cos_f32，一次；设计定稿 §1.5） */
  mfcc_init();

  /* A3-02: 512 点 rfft 实例初始化（独立于 fft.c 256 点实例，一次）。
   * 失败置门控（评审 M-1）：跳过 MEL 行，不再打全 0 误导诊断。 */
  if (mel_init() != 0) {
    printf("mel_init failed, MEL disabled\r\n");
    s_mel_ok = false;
  }

  /* A3-02 帧率口径修正：注册逐帧回调（mel_init 失败则不注册，
   * mfcc_feed 出帧仍正常走 MFCC 统计，仅跳过 Mel 计算） */
  if (s_mel_ok) {
    mfcc_set_frame_cb(mel_frame_cb);
  }

  /* P2-收帧栈 512→1024 取证打印（审查官 §8.3-D：把堆余量/栈水位变成可观测值）。
   * 全仓此前零调用 xPortGetFreeHeapSize / uxTaskGetStackHighWaterMark —— 手段留了却没用。
   * specTask 作为运行期 USART1 唯一打印者，启动后打一次四任务栈水位 + 堆余量，便于回归
   * 判断"扩容是否吃掉堆余量近四分之一"是否可接受（预期 2276→约1764B）。 */
  printf("FREERTOS heap free=%luB\r\n",
         (unsigned long)xPortGetFreeHeapSize());
  printf("  stack:HWM default=%lu spec=%lu display=%lu mbSlave=%lu vib=%lu\r\n",
         (unsigned long)uxTaskGetStackHighWaterMark(defaultTaskHandle),
         (unsigned long)uxTaskGetStackHighWaterMark(specTaskHandle),
         (unsigned long)uxTaskGetStackHighWaterMark(displayTaskHandle),
         (unsigned long)uxTaskGetStackHighWaterMark(modbusSlaveTaskHandle),
         (unsigned long)uxTaskGetStackHighWaterMark(mpuTaskHandle));

  for (;;)
  {
    /* 收两帧 → 拼一个 256 点窗口（P1-1 修复后读取逻辑见下） */
    frame_msg_t f1;                       /* 首帧（局部，避免与循环外 msg 混） */
    if (s_pend_has) {
      /* 上一窗失配时挂起的帧：直接作为本窗首帧，不再从队列取 */
      f1 = s_pend_frame;
      s_pend_has = false;
    } else if (xQueueReceive(q, &msg, portMAX_DELAY) != pdTRUE) {
      continue;
    } else {
      f1 = msg;
    }
    /* 首帧进入统计（丢帧恢复：无论后续是否失配，首帧照常统计） */
    n_frames++;
    if (n_frames == 1u) {
      /* 行首必须为 "I2S DMA started"（规格 §3.4 boot 三行契约，后续 FEAT 验收
       * 按此前缀匹配；A1-02 亦如此）。2026-08-29 从 ISR 移入本任务打印 */
      printf("I2S DMA started (first frame idx=%lu)\r\n",
             (unsigned long)f1.frame_index);
    }
    frame_max_stat(n_frames, &f1);
    memcpy(pcm256, f1.pcm, sizeof(f1.pcm));
    idx1 = f1.frame_index;

    if (xQueueReceive(q, &msg, portMAX_DELAY) != pdTRUE) { continue; }
    n_frames++;
    frame_max_stat(n_frames, &msg);
    /* P1-1（审查缺陷）修复：丢帧校验（评审 Important#1）：队列满时 ISR 按策略丢帧，
     * 若第二帧与首帧不连续，拼窗会产生相位跳变 → 虚假宽带分量。
     * 原实现 `continue` 把失配第二帧丢掉 → 每丢一次实际损 2 帧（非注释声称的 1 帧），
     * 且跳过 mfcc_feed 使判决流整窗停摆。现改为挂起为下一窗首帧（真正实现注释语义），
     * 采审查官 §8.3-B 定稿取舍：废弃本窗（停摆 1 窗），但丢帧数 2→1，不硬拼保相位。 */
    if (msg.frame_index != (idx1 + 1u)) {
      s_pend_frame = msg;                 /* 本帧改作下一窗首帧 */
      s_pend_has   = true;
      continue;
    }
    memcpy(&pcm256[I2S_PCM_PER_FRAME], msg.pcm, sizeof(msg.pcm));

    spec_process(pcm256, bands);

    /* ---- FEAT-A7-06 S2: 基线特征快照（供 EVAL 行输出）----
     * E1：原始 PCM（非加窗帧）的均方根与绝对峰值 —— 加窗帧含 Hamming 衰减，
     *     不适合作为能量基线；
     * E2：32 频带能量和 + 最大带号（完整 32 维仍由 BANDS 行采集）。
     * 成本 ~256 乘加/窗 ×125 窗/s ≈ 32k 乘加/s，可忽略。 */
    {
      float32_t sq = 0.0f;
      float32_t pk = 0.0f;
      for (uint32_t i = 0u; i < (uint32_t)SPEC_WINDOW; i++) {
        float32_t v = (float32_t)pcm256[i];
        sq += v * v;
        float32_t a = (v < 0.0f) ? -v : v;
        if (a > pk) { pk = a; }
      }
      arm_sqrt_f32(sq / (float32_t)SPEC_WINDOW, &s_pcm_rms);
      s_pcm_peak = pk;

      uint32_t sum = 0u;
      uint32_t amax = 0u;
      for (uint32_t i = 0u; i < (uint32_t)SPEC_BANDS; i++) {
        sum += bands[i];
        if (bands[i] > bands[amax]) { amax = i; }
      }
      s_band_sum = sum;
      s_band_argmax = amax;
    }

    /* A7-06 §14：噪声底 + 残差比（提示级旁挂；62.5 Hz 刷新，32 次乘加/窗） */
    residual_update(bands, HAL_GetTick());

    /* A3-01: MFCC 前置预处理旁路（设计定稿 §1.5：与频谱吃同段有效数据；
     * 丢帧窗在上方 continue 时两边同弃，流一致。内部 ~4 万乘加/秒。
     * 出帧时同步触发 mel_frame_cb → mel_process（逐帧，100 帧/s）。 */
    mfcc_feed(pcm256, (uint32_t)I2S_PCM_PER_FRAME * 2u);

    /* A3-02: Mel 滤波已改为 mfcc_set_frame_cb(mel_frame_cb) 逐帧回调
     * （2026-08-30 帧率口径修正：原"帧计数轮询+只取最新帧"产生非均匀
     * 10/20ms 跳帧丢 37.5%；GitHub 调研+模拟定论为反模式，回调保证
     * 100 帧/s 规整 10ms 网格。CPU 7.5%→12%，预算内。） */

    /* A2-03: 更新显示快照（写侧临界区，~µs 级；displayTask 5Hz 读） */
    spec_display_update(bands);

    /* A2-04: BANDS 行（一行 32 个 ×100 整数，逗号分隔，~200ms 节流）。
     * 格式对齐 Serial Studio/传感器遥测惯例 + PC 端 A8-02 解析约定
     * （BANDS 前缀过滤数据行）。节流用 tick 差值（非窗口计数），丢窗
     * 不影响节拍。32 整数最长 ~224B → 静态缓冲（约定：大数组静态分配，
     * printf 格式化吃栈——ST 社区 hardfault 头号原因，故不放大栈上）。
     * 一次 snprintf + 一次整帧 Transmit（CSV 单帧惯例），~17ms 阻塞
     * < 队列深度 4 帧×8ms=32ms，不丢音频帧。 */
    TickType_t now = xTaskGetTickCount();
    if ((now - t_bands_last) >= pdMS_TO_TICKS(200u)) {
      t_bands_last = now;
      int32_t len = snprintf(bands_line, sizeof(bands_line), "BANDS ");
      for (uint32_t b = 0u; (b < SPEC_BANDS) && (len > 0); b++) {
        len += snprintf(&bands_line[len], sizeof(bands_line) - (size_t)len,
                        (b == 0u) ? "%lu" : ",%lu",
                        (unsigned long)bands[b]);
        if (len >= (int32_t)sizeof(bands_line)) { break; }
      }
      /* 评审 I-1 同款（A3-02 顺手闭环，防缺陷模式扩散）：钳位再补行尾 */
      if (len > (int32_t)sizeof(bands_line) - 3) {
        len = (int32_t)sizeof(bands_line) - 3;
      }
      if (len > 0) {
        (void)snprintf(&bands_line[len], sizeof(bands_line) - (size_t)len,
                       "\r\n");
        (void)HAL_UART_Transmit(&huart1, (uint8_t *)bands_line,
                                (uint16_t)strlen(bands_line), 100u);
      }
    }

    /* 16ms/窗 × 32 ≈ 0.5s 打印一次，避免串口刷屏
     * AC-01 证据行：peak_bin 期望 ∈ [15,17]（1kHz/62.5Hz=16） */
    if ((++n_proc % 32u) == 0u) {
      uint32_t pk    = spec_peak_bin();
      uint32_t mag   = spec_peak_mag();
      uint32_t noise = spec_noise_floor();
      uint32_t ratio = (noise != 0u) ? (mag / noise) : 0u;
      printf("SPEC peak_bin=%lu mag=%lu/100 noise=%lu/100 ratio=%lu\r\n",
             (unsigned long)pk, (unsigned long)mag,
             (unsigned long)noise, (unsigned long)ratio);

      /* OLED I2C 错误计数顺带打印（评审 Important#2：USART1 单写者——
       * BUG-003 规则，运行期只允许本任务写串口；原 DisplayTask 内打印
       * 与本任务并发调用 HAL_UART_Transmit 不可重入 → 丢行/交错）。
       * 仅错误计数变化时打印（AC-07 不刷屏判据不变）。 */
      uint32_t oled_err = OLED_ErrCount();
      if (oled_err != oled_last_err) {
        printf("OLED i2c err count=%lu (wiring/addr?)\r\n",
               (unsigned long)oled_err);
        oled_last_err = oled_err;
      }
    }

    /* A3-01: MFCC 预处理统计行（设计定稿：tick 差值 1s 节流，整数缩放）。
     * AC-01 证据：f 每秒 +100（10ms 帧移）；AC-02 证据：wmid 有声时
     * 数量级响应、静音≈0。USART1 单写者规则：本任务是唯一 printf 侧。 */
    TickType_t t_mfcc_now = xTaskGetTickCount();
    if ((t_mfcc_now - t_mfcc_last) >= pdMS_TO_TICKS(1000u)) {
      mfcc_stat_t st;
      mfcc_get_stat(&st);
      printf("MFCC f=%lu w0=%ld wmid=%ld e=%ld\r\n",
             (unsigned long)st.frame_idx,
             (long)st.w0_x1000, (long)st.wmid_x1000,
             (long)st.energy_x100);
      t_mfcc_last = t_mfcc_now;
    }

    /* A3-02: MEL 行（b=峰值带 argmax + m=32 维能量 ×1 整数，1s 节流）。
     * AC 判据：静音→全维≈0；1kHz 音→b=7（gen_mel_table.py 预测）；
     * 吹气→宽带响应（b 低频带 + 高带同升）。
     * 坑 3 预防：整帧一次 Transmit + 静态缓冲（BANDS 同款惯例）；~270B
     * ≈ 23ms，与 BANDS(200ms)/MFCC(1s) 偶发同窗最坏 ~44ms 略超队列深度
     * 32ms → 偶尔丢 1 音频帧（f=99/s，判据 ≥98 容许；超标则拆 2 行降级）。 */
    TickType_t t_mel_now = xTaskGetTickCount();
    if (s_mel_ok && ((t_mel_now - t_mel_last) >= pdMS_TO_TICKS(1000u))) {
      t_mel_last = t_mel_now;
      uint32_t peak = 0u;
      for (uint32_t b = 1u; b < MEL_NB_BANDS; b++) {
        if (s_mel_vals[b] > s_mel_vals[peak]) { peak = b; }
      }
      int32_t len = snprintf(mel_line, sizeof(mel_line), "MEL b=%lu m=",
                             (unsigned long)peak);
      for (uint32_t b = 0u; (b < MEL_NB_BANDS) && (len > 0); b++) {
        len += snprintf(&mel_line[len], sizeof(mel_line) - (size_t)len,
                        (b == 0u) ? "%ld" : ",%ld",
                        (long)s_mel_vals[b]);   /* 坑 6：显式强转防符号陷阱 */
        if (len >= (int32_t)sizeof(mel_line)) { break; }
      }
      /* 评审 I-1：len 可超缓冲长（snprintf 返回"本应写入"长度）——
       * 先钳位再补行尾，否则 &mel_line[len] 越界 + size_t 下溢。 */
      if (len > (int32_t)sizeof(mel_line) - 3) {
        len = (int32_t)sizeof(mel_line) - 3;
      }
      if (len > 0) {
        (void)snprintf(&mel_line[len], sizeof(mel_line) - (size_t)len,
                       "\r\n");
        (void)HAL_UART_Transmit(&huart1, (uint8_t *)mel_line,
                                (uint16_t)strlen(mel_line), 100u);
      }
    }

    /* A3-03: MFCC13 行（13 维系数 ×100 整数定标 %ld，1s 节流）。
     * 前缀 MFCC13 区别于 A3-01 的 "MFCC f=..." 统计行（前缀过滤防撞行）。
     * AC 判据：静音→c0≈-11000 常数地板、其余≈0；1kHz 音→b=7 能量集中
     * →低 k 维显著；吹气→宽谱形差异。坑 6：newlib-nano 无 %f → ×100
     * 定标（设计 §1.5）；坑 3 预防同 MEL：整帧一次 Transmit + 静态缓冲。
     * ~90B ≈ 8ms，串口预算内（§1.5 第五节）。 */
    TickType_t t_dct_now = xTaskGetTickCount();
    if (s_mel_ok && ((t_dct_now - t_dct_last) >= pdMS_TO_TICKS(1000u))) {  /* 评审 M-1：与 MEL 行同款门控 */
      t_dct_last = t_dct_now;
      int32_t len = snprintf(dct_line, sizeof(dct_line), "MFCC13 c=");
      for (uint32_t k = 0u; (k < MFCC_DCT_OUT) && (len > 0); k++) {
        len += snprintf(&dct_line[len], sizeof(dct_line) - (size_t)len,
                        (k == 0u) ? "%ld" : ",%ld",
                        (long)(s_mfcc13[k] * 100.0f));
        if (len >= (int32_t)sizeof(dct_line)) { break; }
      }
      if (len > (int32_t)sizeof(dct_line) - 3) {   /* 评审 I-1 同款钳位 */
        len = (int32_t)sizeof(dct_line) - 3;
      }
      if (len > 0) {
        (void)snprintf(&dct_line[len], sizeof(dct_line) - (size_t)len,
                       "\r\n");
        (void)HAL_UART_Transmit(&huart1, (uint8_t *)dct_line,
                                (uint16_t)strlen(dct_line), 100u);
      }
    }

    /* A4-02: DMIN 行（瞬时 d + 1s 窗峰值 m，均 ×100 整数定标 %ld，1s 节流）。
     * 前缀 DMIN 区别于其他行（坑 4：采集解析前缀过滤防撞行）。
     * ×100 定标（坑 5：newlib-nano 无 %f）；坑 4 预防同上：整行一次
     * Transmit + 静态缓冲。~18B ≈ 2ms，串口预算内（§1.5 三）。 */
    TickType_t t_dmin_now = xTaskGetTickCount();
    if (s_mel_ok && ((t_dmin_now - t_dmin_last) >= pdMS_TO_TICKS(1000u))) {  /* 坑 7：同 s_mel_ok 门控 */
      t_dmin_last = t_dmin_now;
      int32_t len = snprintf(dmin_line, sizeof(dmin_line),
                             "DMIN d=%ld m=%ld\r\n",
                             (long)(s_dmin * 100.0f),
                             (long)(s_dmin_peak * 100.0f));
      if (len < 0) {
        len = 0;                          /* 编码错误防御（评审 M-5） */
      }
      if ((size_t)len >= sizeof(dmin_line)) {
        len = (int32_t)sizeof(dmin_line) - 1;  /* 钳位（评审 M-5） */
      }
      if (len >= 2 && (dmin_line[len - 2] != '\r' || dmin_line[len - 1] != '\n')) {
        dmin_line[len - 2] = '\r';        /* 截断丢行尾时补 \r\n（防行粘连） */
        dmin_line[len - 1] = '\n';
      }
      s_dmin_peak = 0.0f;   /* 窗结束清零，下一秒重新累积 */
      if (len > 0) {
        (void)HAL_UART_Transmit(&huart1, (uint8_t *)dmin_line,
                                (uint16_t)len, 100u);
      }
    }

    /* ---- FEAT-A7-09：资源水位 60 s 一次（V13/V14 长跑堆/栈余量；HWM 单位=字×4B）---- */
    {
      static TickType_t t_res_last = 0u;
      TickType_t t_res_now = xTaskGetTickCount();
      if ((t_res_now - t_res_last) >= pdMS_TO_TICKS(60000u)) {
        t_res_last = t_res_now;
        printf("RES,heap=%lu,vib_hwm=%lu,spec_hwm=%lu\r\n",
               (unsigned long)xPortGetFreeHeapSize(),
               (unsigned long)uxTaskGetStackHighWaterMark(mpuTaskHandle),
               (unsigned long)uxTaskGetStackHighWaterMark(specTaskHandle));
      }
    }

    /* ---- FEAT-A7-09 声振互补 P1：FUSE 行 1 Hz（只读快照，不改任何判决/寄存器）----
     * A = 声学防抖状态（s_alarm_state，本任务维护）；V = 振动逐项阈值防抖（mpu6050.c）：
     *   0 正常 / 1 异常 / U 未知（基线未建成，或丢窗 >3 s ⇒ 按"仅声学"处理，⛔ 不当作正常）
     * LV：按 fusion_mode 计算（FEAT-A7-10 P2：mode0 仅声学 A=1→2；mode1 互证；mode2 仅振动）。
     * ⚠️ P2 起 LV 同时写 reg11 并驱动蜂鸣器（L2 响）；仍不改 debounce、不改 OLED。 */
    {
      static TickType_t t_fuse_last = 0u;
      TickType_t t_fuse_now = xTaskGetTickCount();
      if ((t_fuse_now - t_fuse_last) >= pdMS_TO_TICKS(1000u)) {
        vib_fuse_t f;
        int a, vv, lv;
        char vch;
        t_fuse_last = t_fuse_now;
        mpu6050_get_fuse(&f);
        a  = s_alarm_state;
        vv = (f.v == VIB_V_UNKNOWN) ? -1 : (int)f.v;
        /* FEAT-A7-10：LV 按 fusion_mode 计算（mode0 仅声学 A=1→2 / mode1 互证 / mode2 仅振动） */
        lv = (int)mpu6050_calc_level(a, &f);
        vch = (vv < 0) ? 'U' : (char)('0' + vv);
        printf("FUSE,%d,%c,%d,%u\r\n", a, vch, lv, (unsigned)f.hit);
        /* FEAT-A7-10：蜂鸣器仅 L2 响（有源蜂鸣器；PE6 高=响，低=停；gpio.c 已初始化为输出低） */
        HAL_GPIO_WritePin(BUZZER_GPIO_Port, BUZZER_Pin,
                          (lv == 2) ? GPIO_PIN_SET : GPIO_PIN_RESET);
      }
    }

    /* A4-03: ALARM 事件打印（事件触发即时打印，不走 1s 节流——坑 1 预防）。
     * s_prev_alarm 由 mel_frame_cb 沿跳变置 0(解除)/1(报警)，本块检测到
     * 待打印事件即打印并复位 -1（不漏报、不刷屏）。格式供 §3.2/§3.3
     * 边界用例记录（AC-01/AC-02 判据行）：
     *   ALARM on  src=consec|mofn n=<触发帧数≥30>
     *   ALARM off n=<连续正常帧数=60>
     * 事件行与 DMIN 行独立 → 触发/解除瞬间即见，不依赖 1s 快照。 */
    if (s_prev_alarm >= 0) {
      if (s_prev_alarm) {
        /* A7-06 §14：追加 conf/res 提示字段（只读旁挂，判决已由 debounce 定稿）。
         *   conf=1 残差确认（比值 > 4.0）｜0 疑似（不足 4 倍，多为环境声） */
        printf("ALARM on src=%s n=%lu conf=%u res=%ld\r\n",
               (s_alarm_src == (int)DB_SRC_MOFN) ? "mofn" : "consec",
               (unsigned long)s_alarm_count,
               (unsigned int)s_res_confirmed,
               (long)(s_res_at_alarm * 100.0f));
      } else {
        printf("ALARM off n=%lu\r\n", (unsigned long)s_alarm_count);
      }
      s_prev_alarm = -1;   /* 复位标志，等待下次状态变化 */
    }
  }
}

/* ---- FEAT-A2-03: OLED 显示任务 ----
 * 节奏：先 osDelay(1000) 让 main.c 的自检网格画面可见（AC-09），
 * 之后每 200ms（PROJECT_PLAN §5.1）取频谱快照重绘。
 * 页式刷新 8×129B @400kHz ≈25ms 阻塞——Normal 优先级下可接受，
 * 音频链路（DMA ISR + specTask）不受影响。 */
static void DisplayTask(void *argument)
{
  (void)argument;
  static uint32_t bands32[SPEC_BANDS];   /* 快照拷贝（静态，避免压栈） */

  osDelay(1000);                          /* 自检画面展示窗口 */

  for (;;)
  {
    spec_display_get(bands32);
    OLED_DrawSpectrum(bands32);
    /* I2C 错误打印已移至 specTask（评审 Important#2：USART1 单写者，
     * BUG-003 规则——本任务不得写串口） */
    osDelay(200);
  }
}

/* ---- FEAT-A7-02: 独立看门狗喂狗任务 ----
 * 红线圈：喂狗只能在【任务上下文】调用，ISR 严禁喂（中断活着不代表主流程活着，
 * ISR 喂会掩盖死机使看门狗失去意义）。
 * 惰性启动：在任务上下文首次执行 IWDG_DRV_Init（启动计数），随即便在 200ms
 * 循环内 Refresh——规避"使能早于首喂 → 烧录即循环复位"坑。
 * 喂狗周期 200ms << IWDG 超时 1s（留 >30% 余量，并容纳 LSI ±7% 漂移与调度抖动）。 */
static void WDTPollTask(void *argument)
{
  (void)argument;

  if (IWDG_DRV_Init() != 0) {
    /* 初始化失败也回调 HAL_OK 多半不可能（HAL_IWDG_Init 校验失败才可能），
     * 此处打日志定位即可，不阻塞（看门狗若未启动也无复位风险）。 */
    printf("WDT init fail\r\n");
  }

  for (;;)
  {
    (void)IWDG_DRV_Refresh();
    osDelay(200);
  }
}
/* USER CODE END Application */

