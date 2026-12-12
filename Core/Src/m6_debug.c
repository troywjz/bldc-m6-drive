#include "m6_debug.h"
#include "rs485.h"
#include "m6_driver.h"
#include <string.h>

#define M6_TX_TIMEOUT_MS   100U
#define M6_TOTAL_RX_MS     40U
#define M6_MOTION_ARM_KEY  0x4D36534CU
#define M6_MOTION_SAFE_KEY 0x43555450U
#define M6_MOTION_MODE     0x02U

volatile uint32_t m6_protocol_selftest = 0U;

/* 独立保存的四个速度命令，用于启动时验证实际速度帧编码函数。 */
static const uint8_t m6_expected_velocity_frames[4][M6_DEBUG_TX_CAPACITY] =
{
  {0x01U, 0x64U, 0x00U, 0x0AU, 0U, 0U, 0U, 0U, 0U, 0x9FU},
  {0x01U, 0x64U, 0xFFU, 0xF6U, 0U, 0U, 0U, 0U, 0U, 0x96U},
  {0x01U, 0x64U, 0x00U, 0x1EU, 0U, 0U, 0U, 0U, 0U, 0x18U},
  {0x01U, 0x64U, 0xFFU, 0xE2U, 0U, 0U, 0U, 0U, 0U, 0x11U}
};

volatile M6_DebugMailbox g_m6_debug_mailbox;
volatile M6_DebugHistory g_m6_debug_history;
volatile M6_MotionMailbox g_m6_motion;
volatile uint8_t m6_cmd = 0U;
volatile uint8_t m6_rx[M6_DEBUG_RX_CAPACITY];
volatile uint16_t m6_rx_len = 0U;
volatile uint32_t m6_tx_status = HAL_OK;

/* 以下缓存仅在本次上电后收到有效响应时成立。 */
static uint8_t m6_mode_cache_valid;
static uint8_t m6_mode_cache_value;
static uint32_t m6_mode_cache_ms;
static uint8_t m6_zero_cache_valid;
static uint32_t m6_zero_cache_ms;

/* 启动时逐字节核对实际编码器输出，失败时禁止所有限时运动。 */
static void M6_RunProtocolSelfTest(void)
{
  static const int16_t values[4] = {10, -10, 30, -30};
  uint8_t frame[M6_DEBUG_TX_CAPACITY];
  uint32_t i;
  m6_protocol_selftest = 0U;
  for (i = 0U; i < 4U; i++)
  {
    if ((M6_BuildVelocityFrame(values[i], frame) == 0U) ||
        (memcmp(frame, m6_expected_velocity_frames[i], M6_DEBUG_TX_CAPACITY) != 0))
    {
      return;
    }
  }
  m6_protocol_selftest = 1U;
}

/* 判断请求是否严格属于当前允许的安全诊断集合。 */
static uint32_t M6_IsAllowedFrame(const uint8_t *frame, uint8_t length)
{
  if (length != M6_DEBUG_TX_CAPACITY)
  {
    return 0U;
  }
  if ((memcmp(frame, m6_query_id, M6_DEBUG_TX_CAPACITY) == 0) ||
      (memcmp(frame, m6_zero_speed, M6_DEBUG_TX_CAPACITY) == 0) ||
      (memcmp(frame, m6_query_mode, M6_DEBUG_TX_CAPACITY) == 0) ||
      (memcmp(frame, m6_query_74, M6_DEBUG_TX_CAPACITY) == 0) ||
      (memcmp(frame, m6_query_version, M6_DEBUG_TX_CAPACITY) == 0))
  {
    return 1U;
  }
  return 0U;
}

/* 把本次事务复制到循环历史，供 GDB 检查原始收发内容。 */
static void M6_SaveHistory(uint32_t seq)
{
  uint32_t index = g_m6_debug_history.write_index % M6_DEBUG_HISTORY_CAPACITY;
  volatile M6_DebugHistoryEntry *entry = &g_m6_debug_history.entry[index];
  uint32_t i;
  entry->seq = seq;
  entry->start_ms = g_m6_debug_mailbox.start_ms;
  entry->end_ms = g_m6_debug_mailbox.end_ms;
  entry->uart_sr = g_m6_debug_mailbox.uart_sr;
  entry->first_rx_sr = g_m6_debug_mailbox.first_rx_sr;
  entry->uart_error_flags = g_m6_debug_mailbox.uart_error_flags;
  entry->hal_status = g_m6_debug_mailbox.hal_status;
  entry->status = g_m6_debug_mailbox.status;
  entry->crc_status = g_m6_debug_mailbox.crc_status;
  entry->crc_calculated = g_m6_debug_mailbox.crc_calculated;
  entry->crc_received = g_m6_debug_mailbox.crc_received;
  entry->tx_len = g_m6_debug_mailbox.tx_len;
  for (i = 0U; i < M6_DEBUG_TX_CAPACITY; i++)
  {
    entry->tx[i] = g_m6_debug_mailbox.tx[i];
  }
  entry->rx_len = g_m6_debug_mailbox.rx_len;
  for (i = 0U; i < M6_DEBUG_RX_CAPACITY; i++)
  {
    entry->rx[i] = g_m6_debug_mailbox.rx[i];
  }
  __DMB();
  g_m6_debug_history.write_index = (index + 1U) % M6_DEBUG_HISTORY_CAPACITY;
  if (g_m6_debug_history.count < M6_DEBUG_HISTORY_CAPACITY)
  {
    g_m6_debug_history.count++;
  }
}

/* 清理并记录被安全策略拒绝的请求，避免保留旧响应数据。 */
static void M6_RejectRequest(uint32_t seq, uint32_t status)
{
  uint32_t i;
  g_m6_debug_mailbox.start_ms = HAL_GetTick();
  g_m6_debug_mailbox.end_ms = g_m6_debug_mailbox.start_ms;
  g_m6_debug_mailbox.rx_len = 0U;
  g_m6_debug_mailbox.uart_sr = 0U;
  g_m6_debug_mailbox.first_rx_sr = 0U;
  g_m6_debug_mailbox.uart_error_flags = 0U;
  g_m6_debug_mailbox.hal_status = HAL_ERROR;
  g_m6_debug_mailbox.crc_status = M6_DEBUG_CRC_UNCHECKED;
  g_m6_debug_mailbox.crc_calculated = 0U;
  g_m6_debug_mailbox.crc_received = 0U;
  g_m6_debug_mailbox.status = status;
  for (i = 0U; i < M6_DEBUG_RX_CAPACITY; i++)
  {
    g_m6_debug_mailbox.rx[i] = 0U;
    m6_rx[i] = 0U;
  }
  m6_rx_len = 0U;
  M6_SaveHistory(seq);
  __DMB();
  g_m6_debug_mailbox.done_seq = seq;
}

/* 用阻塞式 HAL 发送并直接轮询 USART1 接收，精确记录 UART 错误。 */
static void M6_TransferTimeout(const uint8_t *frame, uint8_t length, uint32_t seq,
                               uint32_t tx_timeout_ms, uint32_t response_timeout_ms)
{
  uint8_t local_tx[M6_DEBUG_TX_CAPACITY];
  uint32_t i;

  g_m6_debug_mailbox.status = M6_DEBUG_STATUS_PENDING;
  g_m6_debug_mailbox.start_ms = HAL_GetTick();
  g_m6_debug_mailbox.end_ms = 0U;
  g_m6_debug_mailbox.tx_len = length;
  g_m6_debug_mailbox.rx_len = 0U;
  g_m6_debug_mailbox.uart_sr = 0U;
  g_m6_debug_mailbox.first_rx_sr = 0U;
  g_m6_debug_mailbox.uart_error_flags = 0U;
  g_m6_debug_mailbox.hal_status = HAL_OK;
  g_m6_debug_mailbox.crc_status = M6_DEBUG_CRC_UNCHECKED;
  g_m6_debug_mailbox.crc_calculated = 0U;
  g_m6_debug_mailbox.crc_received = 0U;
  if (memcmp(frame, m6_query_mode, M6_DEBUG_TX_CAPACITY) == 0)
  {
    m6_mode_cache_valid = 0U;
  }
  if (memcmp(frame, m6_zero_speed, M6_DEBUG_TX_CAPACITY) == 0)
  {
    m6_zero_cache_valid = 0U;
  }
  if ((frame[0] == 0x01U) && (frame[1] == 0xA0U))
  {
    m6_mode_cache_valid = 0U;
  }
  m6_rx_len = 0U;
  for (i = 0U; i < M6_DEBUG_RX_CAPACITY; i++)
  {
    g_m6_debug_mailbox.rx[i] = 0U;
    m6_rx[i] = 0U;
  }
  for (i = 0U; i < M6_DEBUG_TX_CAPACITY; i++)
  {
    local_tx[i] = (i < length) ? frame[i] : 0U;
    g_m6_debug_mailbox.tx[i] = local_tx[i];
  }

  /* 通信层只处理线路和收发，诊断层负责计数与记录。 */
  RS485_Result rx;
  g_m6_debug_history.tx_count++;
  m6_tx_status = RS485_Exchange(local_tx, tx_timeout_ms, response_timeout_ms, &rx);
  g_m6_debug_mailbox.hal_status = m6_tx_status;
  g_m6_debug_mailbox.uart_sr = rx.sr;
  g_m6_debug_mailbox.first_rx_sr = rx.first_sr;
  g_m6_debug_mailbox.uart_error_flags = rx.errors;
  g_m6_debug_history.stale_rx_discard_count += rx.stale;
  g_m6_debug_history.rx_count += rx.count;
  if (rx.errors || m6_tx_status != HAL_OK) g_m6_debug_history.uart_error_count++;
  m6_rx_len = g_m6_debug_mailbox.rx_len = rx.count;
  for (i = 0; i < rx.count; ++i) m6_rx[i] = g_m6_debug_mailbox.rx[i] = rx.data[i];
  if (m6_tx_status != HAL_OK) {
    g_m6_debug_mailbox.status = M6_DEBUG_STATUS_UART_ERROR;
    g_m6_debug_history.crc_unchecked_count++;
    goto transfer_done;
  }
  if (g_m6_debug_mailbox.uart_error_flags != 0U)
  {
    g_m6_debug_mailbox.status = M6_DEBUG_STATUS_UART_ERROR;
    g_m6_debug_history.crc_unchecked_count++;
  }
  else if (g_m6_debug_mailbox.rx_len == 0U)
  {
    g_m6_debug_mailbox.status = M6_DEBUG_STATUS_TIMEOUT;
    g_m6_debug_history.timeout_count++;
    g_m6_debug_history.crc_unchecked_count++;
  }
  else if (g_m6_debug_mailbox.rx_len < M6_DEBUG_TX_CAPACITY)
  {
    g_m6_debug_mailbox.status = M6_DEBUG_STATUS_BAD_LENGTH;
    g_m6_debug_history.short_frame_count++;
    g_m6_debug_history.crc_unchecked_count++;
  }
  else
  {
    g_m6_debug_mailbox.crc_calculated = M6_Crc8Maxim(
      (const uint8_t *)g_m6_debug_mailbox.rx, (uint8_t)(M6_DEBUG_TX_CAPACITY - 1U));
    g_m6_debug_mailbox.crc_received = g_m6_debug_mailbox.rx[M6_DEBUG_TX_CAPACITY - 1U];
    if (g_m6_debug_mailbox.crc_calculated == g_m6_debug_mailbox.crc_received)
    {
      g_m6_debug_mailbox.crc_status = M6_DEBUG_CRC_VALID;
      g_m6_debug_history.crc_valid_count++;
      g_m6_debug_mailbox.status = M6_DEBUG_STATUS_OK;
    }
    else
    {
      g_m6_debug_mailbox.crc_status = M6_DEBUG_CRC_INVALID;
      g_m6_debug_history.crc_error_count++;
      g_m6_debug_mailbox.status = M6_DEBUG_STATUS_CRC_ERROR;
    }
  }

  /* 只把 CRC、地址、应答码和故障字段都匹配的回复写入运动前置条件缓存。 */
  if (memcmp(frame, m6_query_mode, M6_DEBUG_TX_CAPACITY) == 0)
  {
    m6_mode_cache_valid = (uint8_t)(
      (g_m6_debug_mailbox.status == M6_DEBUG_STATUS_OK) &&
      (g_m6_debug_mailbox.rx[0] == 0x01U) &&
      (g_m6_debug_mailbox.rx[1] == 0x76U) &&
      (g_m6_debug_mailbox.rx[8] == 0U));
    if (m6_mode_cache_valid != 0U)
    {
      m6_mode_cache_value = g_m6_debug_mailbox.rx[2];
      m6_mode_cache_ms = HAL_GetTick();
    }
  }
  if (memcmp(frame, m6_zero_speed, M6_DEBUG_TX_CAPACITY) == 0)
  {
    m6_zero_cache_valid = (uint8_t)(
      (g_m6_debug_mailbox.status == M6_DEBUG_STATUS_OK) &&
      (g_m6_debug_mailbox.rx[0] == 0x01U) &&
      (g_m6_debug_mailbox.rx[1] == 0x65U) &&
      (g_m6_debug_mailbox.rx[8] == 0U));
    if (m6_zero_cache_valid != 0U)
    {
      m6_zero_cache_ms = HAL_GetTick();
    }
  }

transfer_done:
  g_m6_debug_mailbox.end_ms = HAL_GetTick();
  __DMB();
  M6_SaveHistory(seq);
  __DMB();
  g_m6_debug_mailbox.done_seq = seq;
}

/* 普通诊断帧使用原有的100ms发送与40ms接收时间界限。 */
static void M6_Transfer(const uint8_t *frame, uint8_t length, uint32_t seq)
{
  M6_TransferTimeout(frame, length, seq, M6_TX_TIMEOUT_MS, M6_TOTAL_RX_MS);
}

/* 为固件控制的每一步动作分配主诊断序号并记录收发历史。 */
static void M6_MotionSend(const uint8_t *frame, uint32_t tx_timeout_ms,
                          uint32_t rx_timeout_ms)
{
  uint32_t seq = g_m6_debug_mailbox.seq + 1U;
  uint32_t i;
  if (seq == 0U) { seq = 1U; }
  for (i = 0U; i < M6_DEBUG_TX_CAPACITY; i++)
  {
    g_m6_debug_mailbox.tx[i] = frame[i];
  }
  g_m6_debug_mailbox.tx_len = M6_DEBUG_TX_CAPACITY;
  __DMB();
  g_m6_debug_mailbox.seq = seq;
  g_m6_motion.tx_count++;
  M6_TransferTimeout(frame, M6_DEBUG_TX_CAPACITY, seq, tx_timeout_ms, rx_timeout_ms);
  g_m6_motion.last_status = g_m6_debug_mailbox.status;
}

/* 检查电机响应的CRC、地址、应答码和故障字节。 */
static uint32_t M6_MotionResponseOK(uint8_t expected_opcode)
{
  return (g_m6_debug_mailbox.status == M6_DEBUG_STATUS_OK) &&
         (g_m6_debug_mailbox.crc_status == M6_DEBUG_CRC_VALID) &&
         (g_m6_debug_mailbox.rx_len == M6_DEBUG_TX_CAPACITY) &&
         (g_m6_debug_mailbox.rx[0] == 0x01U) &&
         (g_m6_debug_mailbox.rx[1] == expected_opcode) &&
         (g_m6_debug_mailbox.rx[8] == 0U);
}

/* 发送三次零速帧并保留每次结果；任何一次无效都要求人工断电。 */
static uint32_t M6_MotionStopRetries(void)
{
  uint32_t attempt;
  uint32_t all_valid = 1U;
  g_m6_motion.stage = M6_MOTION_STAGE_STOP_RETRY;
  for (attempt = 0U; attempt < 3U; attempt++)
  {
    uint32_t i;
    if (attempt != 0U) { HAL_Delay(10U); }
    M6_MotionSend(m6_zero_speed, 10U, 10U);
    g_m6_motion.stop_attempts++;
    g_m6_motion.last_stop_rx_len = g_m6_debug_mailbox.rx_len;
    if (g_m6_motion.last_stop_rx_len > M6_DEBUG_TX_CAPACITY)
    {
      g_m6_motion.last_stop_rx_len = M6_DEBUG_TX_CAPACITY;
    }
    for (i = 0U; i < M6_DEBUG_TX_CAPACITY; i++)
    {
      g_m6_motion.last_stop_rx[i] = (i < g_m6_motion.last_stop_rx_len) ?
        g_m6_debug_mailbox.rx[i] : 0U;
    }
    g_m6_motion.last_stop_status = g_m6_debug_mailbox.status;
    g_m6_motion.last_stop_crc_status = g_m6_debug_mailbox.crc_status;
    if (M6_MotionResponseOK(0x65U))
    {
      g_m6_motion.valid_stop_responses++;
    }
    else
    {
      all_valid = 0U;
    }
  }
  return all_valid;
}

/* 结束动作并在最后发布完成序号，状态只表示固件流程执行结果。 */
static void M6_MotionFinish(uint32_t seq, uint32_t state, uint32_t result)
{
  g_m6_motion.stage = M6_MOTION_STAGE_COMPLETE;
  g_m6_motion.result = result;
  g_m6_motion.state = state;
  g_m6_motion.end_ms = HAL_GetTick();
  __DMB();
  g_m6_motion.done_seq = seq;
}

/* 判断单次写命令的回包是否为A1且CRC和故障字节有效。 */
static uint32_t M6_MotionWriteAck(uint8_t parameter)
{
  uint8_t frame[M6_DEBUG_TX_CAPACITY];
  M6_BuildControlFrame(0xA0U, parameter, frame);
  M6_MotionSend(frame, M6_TX_TIMEOUT_MS, M6_TOTAL_RX_MS);
  if (g_m6_debug_mailbox.rx_len == 0U)
  {
    return M6_MOTION_RESULT_NO_ACK;
  }
  if (!M6_MotionResponseOK(0xA1U))
  {
    return M6_MOTION_RESULT_BAD_RESPONSE;
  }
  return M6_MOTION_RESULT_OK;
}

/* 在运行时确认参数和新鲜前置条件后执行限时低速动作。 */
static uint32_t M6_RunBoundedBurst(int32_t raw, uint32_t duration_ms,
                                  uint32_t period_ms, uint32_t arm_key,
                                  uint32_t safety_confirm)
{
  uint32_t now;
  uint32_t burst_start;
  uint32_t next_tx;
  uint32_t result = M6_MOTION_RESULT_OK;
  uint32_t stop_valid;
  if (((raw != 10) && (raw != -10) && (raw != 30) && (raw != -30)) ||
      (duration_ms < 100U) || (duration_ms > 500U) ||
      (period_ms < 10U) || (period_ms > 20U) ||
      (arm_key != M6_MOTION_ARM_KEY) ||
      (safety_confirm != M6_MOTION_SAFE_KEY) ||
      (m6_protocol_selftest != 1U))
  {
    return M6_MOTION_RESULT_BAD_CONFIG;
  }
  now = HAL_GetTick();
  if ((m6_mode_cache_valid == 0U) || (m6_zero_cache_valid == 0U) ||
      ((now - m6_mode_cache_ms) >= 10000U) ||
      ((now - m6_zero_cache_ms) >= 10000U))
  {
    return M6_MOTION_RESULT_STALE_PREREQUISITE;
  }
  if (m6_mode_cache_value != M6_MOTION_MODE)
  {
    return M6_MOTION_RESULT_MODE_MISMATCH;
  }
  g_m6_motion.mode_before = m6_mode_cache_value;
  g_m6_motion.mode_after = 0xFFFFFFFFU;
  /* 授权值只允许本次动作使用，重复seq需重新显式授权。 */
  g_m6_motion.arm_key = 0U;
  g_m6_motion.safety_confirm = 0U;

  g_m6_motion.stage = M6_MOTION_STAGE_RECHECK_MODE;
  M6_MotionSend(m6_query_mode, 10U, 10U);
  if (!M6_MotionResponseOK(0x76U) ||
      (g_m6_debug_mailbox.rx[2] != M6_MOTION_MODE) ||
      (m6_mode_cache_valid == 0U) || (m6_mode_cache_value != M6_MOTION_MODE))
  {
    result = M6_MOTION_RESULT_MODE_MISMATCH;
    stop_valid = M6_MotionStopRetries();
    if (stop_valid == 0U) { return M6_MOTION_RESULT_NEED_POWER_CUT; }
    return result;
  }
  g_m6_motion.mode_after = m6_mode_cache_value;

  g_m6_motion.stage = M6_MOTION_STAGE_ZERO_BEFORE_BURST;
  M6_MotionSend(m6_zero_speed, 10U, 10U);
  if (!M6_MotionResponseOK(0x65U))
  {
    result = M6_MOTION_RESULT_ZERO_SPEED_FAILED;
    stop_valid = M6_MotionStopRetries();
    if (stop_valid == 0U) { return M6_MOTION_RESULT_NEED_POWER_CUT; }
    return result;
  }

  /* burst帧复用启动自检过的有符号16位大端编码器。 */
  uint8_t speed_frame[M6_DEBUG_TX_CAPACITY];
  if (M6_BuildVelocityFrame((int16_t)raw, speed_frame) == 0U)
  {
    return M6_MOTION_RESULT_BAD_CONFIG;
  }
  g_m6_motion.stage = M6_MOTION_STAGE_BURST;
  burst_start = HAL_GetTick();
  next_tx = burst_start;
  while ((HAL_GetTick() - burst_start) < duration_ms)
  {
    /* 同时检查总时限，末次等待不得跨过停止时刻。 */
    while ((int32_t)(HAL_GetTick() - next_tx) < 0 &&
           (HAL_GetTick() - burst_start) < duration_ms) { }
    if ((HAL_GetTick() - burst_start) >= duration_ms) { break; }
    M6_MotionSend(speed_frame, 10U, 10U);
    if (g_m6_debug_mailbox.status == M6_DEBUG_STATUS_UART_ERROR ||
        g_m6_debug_mailbox.status == M6_DEBUG_STATUS_TIMEOUT)
    {
      result = M6_MOTION_RESULT_ABORT_UART;
      break;
    }
    if (g_m6_debug_mailbox.status == M6_DEBUG_STATUS_CRC_ERROR)
    {
      result = M6_MOTION_RESULT_ABORT_CRC;
      break;
    }
    if ((g_m6_debug_mailbox.rx_len != M6_DEBUG_TX_CAPACITY) ||
        (g_m6_debug_mailbox.crc_status != M6_DEBUG_CRC_VALID) ||
        (g_m6_debug_mailbox.rx[0] != 0x01U) ||
        (g_m6_debug_mailbox.rx[1] != 0x65U))
    {
      result = M6_MOTION_RESULT_ABORT_IDENTITY;
      break;
    }
    if (g_m6_debug_mailbox.rx[8] != 0U)
    {
      result = M6_MOTION_RESULT_ABORT_FAULT;
      break;
    }
    next_tx += period_ms;
    if ((int32_t)(HAL_GetTick() - next_tx) >= 0)
    {
      next_tx = HAL_GetTick() + period_ms;
    }
  }

  stop_valid = M6_MotionStopRetries();
  if (stop_valid == 0U)
  {
    return M6_MOTION_RESULT_NEED_POWER_CUT;
  }
  return result;
}

/* 处理一个运动邮箱命令；锁定状态只能通过重新上电初始化解除。 */
static void M6_MotionPoll(void)
{
  uint32_t seq = g_m6_motion.seq;
  uint32_t result = M6_MOTION_RESULT_NONE;
  uint32_t state = M6_MOTION_STATE_DONE;
  uint32_t action;
  int32_t motion_raw;
  uint32_t motion_duration_ms;
  uint32_t motion_period_ms;
  uint32_t motion_arm_key;
  uint32_t motion_safety_confirm;

  if ((seq == 0U) || (seq == g_m6_motion.done_seq)) { return; }
  __DMB();
  if (g_m6_motion.state == M6_MOTION_STATE_NEED_POWER_CUT)
  {
    M6_MotionFinish(seq, M6_MOTION_STATE_NEED_POWER_CUT,
                    M6_MOTION_RESULT_NEED_POWER_CUT);
    return;
  }
  g_m6_motion.state = M6_MOTION_STATE_PENDING;
  g_m6_motion.result = M6_MOTION_RESULT_NONE;
  g_m6_motion.stage = M6_MOTION_STAGE_IDLE;
  g_m6_motion.tx_count = 0U;
  g_m6_motion.stop_attempts = 0U;
  g_m6_motion.valid_stop_responses = 0U;
  g_m6_motion.last_status = M6_DEBUG_STATUS_IDLE;
  g_m6_motion.last_stop_rx_len = 0U;
  g_m6_motion.last_stop_status = M6_DEBUG_STATUS_IDLE;
  g_m6_motion.last_stop_crc_status = M6_DEBUG_CRC_UNCHECKED;
  g_m6_motion.mode_before = (m6_mode_cache_valid != 0U) ?
    m6_mode_cache_value : 0xFFFFFFFFU;
  g_m6_motion.mode_after = 0xFFFFFFFFU;
  {
    uint32_t i;
    for (i = 0U; i < M6_DEBUG_TX_CAPACITY; i++)
    {
      g_m6_motion.last_stop_rx[i] = 0U;
    }
  }
  g_m6_motion.start_ms = HAL_GetTick();
  g_m6_motion.end_ms = 0U;
  action = g_m6_motion.action;
  motion_raw = g_m6_motion.value_raw;
  motion_duration_ms = g_m6_motion.duration_ms;
  motion_period_ms = g_m6_motion.period_ms;
  motion_arm_key = g_m6_motion.arm_key;
  motion_safety_confirm = g_m6_motion.safety_confirm;
  if (action == 3U)
  {
    /* 动作序号一旦接收就消费授权，任何拒绝后重试都必须重新授权。 */
    g_m6_motion.arm_key = 0U;
    g_m6_motion.safety_confirm = 0U;
  }

  if (action == 3U)
  {
    result = M6_RunBoundedBurst(motion_raw, motion_duration_ms,
                                motion_period_ms, motion_arm_key,
                                motion_safety_confirm);
    if (result == M6_MOTION_RESULT_BAD_CONFIG ||
        result == M6_MOTION_RESULT_STALE_PREREQUISITE)
    {
      state = M6_MOTION_STATE_REJECTED;
    }
    else if (result == M6_MOTION_RESULT_NEED_POWER_CUT)
    {
      state = M6_MOTION_STATE_NEED_POWER_CUT;
    }
  }
  else if ((action == 1U) || (action == 2U))
  {
    g_m6_motion.stage = M6_MOTION_STAGE_ZERO_BEFORE_ACTION;
    M6_MotionSend(m6_zero_speed, M6_TX_TIMEOUT_MS, M6_TOTAL_RX_MS);
    if (!M6_MotionResponseOK(0x65U))
    {
      result = M6_MOTION_RESULT_ZERO_SPEED_FAILED;
    }
    if (result == M6_MOTION_RESULT_NONE)
    {
      g_m6_motion.stage = M6_MOTION_STAGE_SINGLE_WRITE;
      result = M6_MotionWriteAck((action == 1U) ? 0x08U : 0x02U);
    }
  }
  else if (action == 4U)
  {
    g_m6_motion.stage = M6_MOTION_STAGE_SINGLE_WRITE;
    result = M6_MotionWriteAck(0x09U);
  }
  else
  {
    result = M6_MOTION_RESULT_BAD_CONFIG;
    state = M6_MOTION_STATE_REJECTED;
  }
  M6_MotionFinish(seq, state, result);
}

/* 初始化诊断邮箱、历史计数和 RS485 接收态。 */
void M6_DebugInit(void)
{
  memset((void *)&g_m6_debug_mailbox, 0, sizeof(g_m6_debug_mailbox));
  memset((void *)&g_m6_debug_history, 0, sizeof(g_m6_debug_history));
  memset((void *)&g_m6_motion, 0, sizeof(g_m6_motion));
  memset((void *)m6_rx, 0, sizeof(m6_rx));
  m6_mode_cache_valid = 0U;
  m6_mode_cache_value = 0U;
  m6_mode_cache_ms = 0U;
  m6_zero_cache_valid = 0U;
  m6_zero_cache_ms = 0U;
  M6_RunProtocolSelfTest();
  m6_rx_len = 0U;
  m6_cmd = 0U;
  m6_tx_status = HAL_OK;
  HAL_GPIO_WritePin(RS485_EN_GPIO_Port, RS485_EN_Pin, GPIO_PIN_RESET);
  g_m6_debug_mailbox.status = M6_DEBUG_STATUS_IDLE;
  g_m6_debug_mailbox.crc_status = M6_DEBUG_CRC_UNCHECKED;
}

/* 处理旧式命令及 GDB 邮箱，只执行白名单内的固定帧。 */
void M6_DebugPoll(void)
{
  if ((g_m6_motion.seq != 0U) &&
      (g_m6_motion.seq != g_m6_motion.done_seq))
  {
    M6_MotionPoll();
    return;
  }

  uint8_t legacy = m6_cmd;
  if (legacy != 0U)
  {
    const uint8_t *frame = NULL;
    m6_cmd = 0U;
    if (legacy == 1U)
    {
      frame = m6_query_id;
    }
    else if (legacy == 3U)
    {
      frame = m6_zero_speed;
    }
    else if (legacy == 4U)
    {
      frame = m6_query_mode;
    }
    else if (legacy == 5U)
    {
      frame = m6_query_74;
    }
    else if (legacy == 6U)
    {
      frame = m6_query_version;
    }
    if (frame == NULL)
    {
      uint32_t seq = g_m6_debug_mailbox.seq + 1U;
      if (seq == 0U) { seq = 1U; }
      g_m6_debug_mailbox.seq = seq;
      M6_RejectRequest(seq, M6_DEBUG_STATUS_REJECTED);
    }
    else
    {
      uint32_t i;
      uint32_t seq = g_m6_debug_mailbox.seq + 1U;
      if (seq == 0U) { seq = 1U; }
      for (i = 0U; i < M6_DEBUG_TX_CAPACITY; i++)
      {
        g_m6_debug_mailbox.tx[i] = frame[i];
      }
      g_m6_debug_mailbox.tx_len = M6_DEBUG_TX_CAPACITY;
      __DMB();
      g_m6_debug_mailbox.seq = seq;
      M6_Transfer(frame, M6_DEBUG_TX_CAPACITY, seq);
    }
    return;
  }

  uint32_t request_seq = g_m6_debug_mailbox.seq;
  if ((request_seq == g_m6_debug_mailbox.done_seq) || (request_seq == 0U))
  {
    return;
  }
  __DMB();
  if (!M6_IsAllowedFrame((const uint8_t *)g_m6_debug_mailbox.tx,
                         g_m6_debug_mailbox.tx_len))
  {
    uint32_t rejected_status = (g_m6_debug_mailbox.tx_len == M6_DEBUG_TX_CAPACITY) ?
      M6_DEBUG_STATUS_REJECTED : M6_DEBUG_STATUS_BAD_LENGTH;
    M6_RejectRequest(request_seq, rejected_status);
    return;
  }
  uint8_t local_tx[M6_DEBUG_TX_CAPACITY];
  uint32_t i;
  for (i = 0U; i < M6_DEBUG_TX_CAPACITY; i++)
  {
    local_tx[i] = g_m6_debug_mailbox.tx[i];
  }
  M6_Transfer(local_tx, g_m6_debug_mailbox.tx_len, request_seq);
}
