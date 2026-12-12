#pragma once
#include <stdint.h>

/* 当前实测单电机地址 1，广播查 ID 时只接一台。 */
extern const uint8_t m6_query_id[10], m6_query_mode[10], m6_query_74[10],
                     m6_query_version[10], m6_zero_speed[10];
/* CRC、受限速度及单字节子命令编码。 */
uint8_t M6_Crc8Maxim(const uint8_t *data, uint8_t length);
uint32_t M6_BuildVelocityFrame(int16_t raw, uint8_t frame[10]);
void M6_BuildControlFrame(uint8_t opcode, uint8_t parameter, uint8_t frame[10]);
/* 仅对 65 应答解码。电流保留原码，速度按约 0.1 rpm/计数解释。 */
typedef struct {
  int16_t speed_raw, current_raw;
  uint8_t temperature_raw, fault;
} M6_Feedback;
uint32_t M6_DecodeFeedback(const uint8_t frame[10], M6_Feedback *out);
/* 实验性编码，仅生成帧，不自动下发或切换模式。 */
typedef enum { M6_CURRENT, M6_POSITION, M6_BRAKE } M6_Experimental;
uint32_t M6_EncodeExperimental(M6_Experimental kind, int16_t value, uint8_t frame[10]);
