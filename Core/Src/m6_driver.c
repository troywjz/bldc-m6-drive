#include "m6_driver.h"

/* 按 MAXIM/Dallas 反射多项式计算前九字节的 CRC-8。 */
uint8_t M6_Crc8Maxim(const uint8_t *data, uint8_t length)
{
  uint8_t crc = 0U;
  uint8_t i;
  for (i = 0U; i < length; i++)
  {
    uint8_t bit;
    crc ^= data[i];
    for (bit = 0U; bit < 8U; bit++)
    {
      crc = (crc & 1U) ? (uint8_t)((crc >> 1U) ^ 0x8CU) : (uint8_t)(crc >> 1U);
    }
  }
  return crc;
}

/* 构造有符号16位大端速度帧，限制为已核对的正负10或30。 */
uint32_t M6_BuildVelocityFrame(int16_t raw, uint8_t frame[10])
{
  uint16_t value = (uint16_t)raw;
  uint32_t i;
  if ((raw != 10) && (raw != -10) && (raw != 30) && (raw != -30)) { return 0U; }
  for (i = 0U; i < 10; i++) { frame[i] = 0U; }
  frame[0] = 0x01U;
  frame[1] = 0x64U;
  frame[2] = (uint8_t)(value >> 8U);
  frame[3] = (uint8_t)(value & 0xFFU);
  frame[9] = M6_Crc8Maxim(frame, 9U);
  return 1U;
}

/* 把M6单字节命令、参数和CRC-MAXIM构造成完整十字节帧。 */
void M6_BuildControlFrame(uint8_t opcode, uint8_t parameter,
                                 uint8_t frame[10])
{
  uint32_t i;
  for (i = 0U; i < 10; i++) { frame[i] = 0U; }
  frame[0] = 0x01U;
  frame[1] = opcode;
  frame[2] = parameter;
  frame[9] = M6_Crc8Maxim(frame, 9U);
}

/* 协议检查和测试所需的固定十字节命令。 */
const uint8_t m6_query_id[10] =
  {0xC8U, 0x64U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0xDEU};
const uint8_t m6_zero_speed[10] =
  {0x01U, 0x64U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0x50U};
const uint8_t m6_query_mode[10] =
  {0x01U, 0x75U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0x47U};
const uint8_t m6_query_74[10] =
  {0x01U, 0x74U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0x04U};
const uint8_t m6_query_version[10] =
  {0x01U, 0xFDU, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0xFFU};


/* 拒绝地址、应答码或校验错误的帧，保留故障字节供上层处置。 */
uint32_t M6_DecodeFeedback(const uint8_t frame[10], M6_Feedback *out)
{
  if (frame[0] != 1 || frame[1] != 0x65 || M6_Crc8Maxim(frame, 9) != frame[9]) return 0;
  out->speed_raw = (int16_t)((frame[2] << 8) | frame[3]);
  out->current_raw = (int16_t)((frame[4] << 8) | frame[5]);
  out->temperature_raw = frame[7];
  out->fault = frame[8];
  return 1;
}

/* 电流与位置共用 64 给定帧，实际含义由电机模式决定。 */
uint32_t M6_EncodeExperimental(M6_Experimental kind, int16_t value, uint8_t frame[10])
{
  if (kind != M6_CURRENT && kind != M6_POSITION && kind != M6_BRAKE) return 0;
  if ((kind == M6_BRAKE && value != 0) || (kind == M6_POSITION && value < 0)) return 0;
  M6_BuildControlFrame(0x64, (uint8_t)((uint16_t)value >> 8), frame);
  frame[3] = (uint8_t)value;
  if (kind == M6_BRAKE) frame[7] = 0xFF;
  frame[9] = M6_Crc8Maxim(frame, 9);
  return 1;
}
