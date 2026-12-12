/* M6 通信诊断接口与 GDB 可观察数据结构。 */
#ifndef M6_DEBUG_H
#define M6_DEBUG_H

#include "main.h"

#ifdef __cplusplus
extern "C" {
#endif

#define M6_DEBUG_TX_CAPACITY       10U
#define M6_DEBUG_RX_CAPACITY       32U
#define M6_DEBUG_HISTORY_CAPACITY  32U

typedef enum
{
  M6_DEBUG_STATUS_IDLE = 0U,
  M6_DEBUG_STATUS_PENDING,
  M6_DEBUG_STATUS_OK,
  M6_DEBUG_STATUS_TIMEOUT,
  M6_DEBUG_STATUS_UART_ERROR,
  M6_DEBUG_STATUS_REJECTED,
  M6_DEBUG_STATUS_BAD_LENGTH,
  M6_DEBUG_STATUS_CRC_ERROR
} M6_DebugStatus;

typedef enum
{
  M6_DEBUG_CRC_UNCHECKED = 0U,
  M6_DEBUG_CRC_VALID,
  M6_DEBUG_CRC_INVALID
} M6_DebugCrcStatus;

typedef struct
{
  volatile uint32_t seq;                 /* GDB 写入新序号以提交请求 */
  volatile uint32_t done_seq;            /* 固件完成/拒绝的序号 */
  volatile uint8_t tx_len;
  volatile uint8_t tx[M6_DEBUG_TX_CAPACITY];
  volatile uint8_t rx_len;
  volatile uint8_t rx[M6_DEBUG_RX_CAPACITY];
  volatile uint32_t start_ms;
  volatile uint32_t end_ms;
  volatile uint32_t uart_sr;             /* 最后一次接收状态寄存器快照 */
  volatile uint32_t first_rx_sr;         /* 首字节到达时的状态寄存器 */
  volatile uint32_t uart_error_flags;    /* 累积 PE/FE/NE/ORE 位 */
  volatile uint32_t hal_status;
  volatile uint32_t status;
  volatile uint32_t crc_status;
  volatile uint8_t crc_calculated;
  volatile uint8_t crc_received;
} M6_DebugMailbox;

typedef struct
{
  uint32_t seq;
  uint32_t start_ms;
  uint32_t end_ms;
  uint32_t uart_sr;
  uint32_t first_rx_sr;
  uint32_t uart_error_flags;
  uint32_t hal_status;
  uint32_t status;
  uint32_t crc_status;
  uint8_t crc_calculated;
  uint8_t crc_received;
  uint8_t tx_len;
  uint8_t tx[M6_DEBUG_TX_CAPACITY];
  uint8_t rx_len;
  uint8_t rx[M6_DEBUG_RX_CAPACITY];
} M6_DebugHistoryEntry;

typedef struct
{
  volatile uint32_t write_index;
  volatile uint32_t count;
  volatile uint32_t tx_count;
  volatile uint32_t rx_count;
  volatile uint32_t timeout_count;
  volatile uint32_t short_frame_count;
  volatile uint32_t crc_unchecked_count;
  volatile uint32_t crc_valid_count;
  volatile uint32_t crc_error_count;
  volatile uint32_t uart_error_count;
  volatile uint32_t stale_rx_discard_count;
  M6_DebugHistoryEntry entry[M6_DEBUG_HISTORY_CAPACITY];
} M6_DebugHistory;

/* 单次动作与限时运动诊断邮箱；seq/done_seq 使用独立提交序列。 */
typedef enum
{
  M6_MOTION_STATE_IDLE = 0U,
  M6_MOTION_STATE_PENDING,
  M6_MOTION_STATE_DONE,
  M6_MOTION_STATE_REJECTED,
  M6_MOTION_STATE_NEED_POWER_CUT
} M6_MotionState;

typedef enum
{
  M6_MOTION_RESULT_NONE = 0U,
  M6_MOTION_RESULT_OK,
  M6_MOTION_RESULT_NO_ACK,
  M6_MOTION_RESULT_BAD_RESPONSE,
  M6_MOTION_RESULT_BAD_CONFIG,
  M6_MOTION_RESULT_STALE_PREREQUISITE,
  M6_MOTION_RESULT_MODE_MISMATCH,
  M6_MOTION_RESULT_ZERO_SPEED_FAILED,
  M6_MOTION_RESULT_ABORT_UART,
  M6_MOTION_RESULT_ABORT_CRC,
  M6_MOTION_RESULT_ABORT_IDENTITY,
  M6_MOTION_RESULT_ABORT_FAULT,
  M6_MOTION_RESULT_NEED_POWER_CUT
} M6_MotionResult;

typedef enum
{
  M6_MOTION_STAGE_IDLE = 0U,
  M6_MOTION_STAGE_ZERO_BEFORE_ACTION,
  M6_MOTION_STAGE_SINGLE_WRITE,
  M6_MOTION_STAGE_RECHECK_MODE,
  M6_MOTION_STAGE_ZERO_BEFORE_BURST,
  M6_MOTION_STAGE_BURST,
  M6_MOTION_STAGE_STOP_RETRY,
  M6_MOTION_STAGE_COMPLETE
} M6_MotionStage;

typedef struct
{
  volatile uint32_t seq;                 /* GDB 写入新序号以提交动作 */
  volatile uint32_t done_seq;            /* 动作结果与历史提交完成序号 */
  volatile uint32_t action;              /* 1使能、2速度模式、3限时、4失能 */
  volatile int32_t value_raw;            /* 限时速度原始值，仅允许正负10或30 */
  volatile uint32_t duration_ms;         /* 限时运动持续时间 */
  volatile uint32_t period_ms;            /* 限时运动发送周期 */
  volatile uint32_t arm_key;              /* 限时运动运行时授权值 */
  volatile uint32_t safety_confirm;       /* 固定、悬空且备有断电手段确认值 */
  volatile uint32_t state;
  volatile uint32_t result;
  volatile uint32_t stage;
  volatile uint32_t tx_count;
  volatile uint32_t stop_attempts;
  volatile uint32_t valid_stop_responses;
  volatile uint32_t last_status;
  volatile uint32_t mode_before;
  volatile uint32_t mode_after;
  volatile uint32_t start_ms;
  volatile uint32_t end_ms;
  volatile uint8_t last_stop_rx_len;
  volatile uint8_t last_stop_rx[M6_DEBUG_TX_CAPACITY];
  volatile uint32_t last_stop_status;
  volatile uint32_t last_stop_crc_status;
} M6_MotionMailbox;

/* GDB ABI 大小，便于核对调试器中的结构布局。 */
#define M6_DEBUG_MAILBOX_SIZE  ((uint32_t)sizeof(M6_DebugMailbox))
#define M6_DEBUG_HISTORY_ENTRY_SIZE ((uint32_t)sizeof(M6_DebugHistoryEntry))
#define M6_DEBUG_HISTORY_SIZE  ((uint32_t)sizeof(M6_DebugHistory))

extern volatile M6_DebugMailbox g_m6_debug_mailbox;
extern volatile M6_DebugHistory g_m6_debug_history;
extern volatile M6_MotionMailbox g_m6_motion;
extern volatile uint32_t m6_protocol_selftest;
extern volatile uint8_t m6_cmd;           /* 兼容旧 GDB 命令：1/3/4 */
extern volatile uint8_t m6_rx[M6_DEBUG_RX_CAPACITY];
extern volatile uint16_t m6_rx_len;
extern volatile uint32_t m6_tx_status;

void M6_DebugInit(void);
void M6_DebugPoll(void);

#ifdef __cplusplus
}
#endif

#endif
