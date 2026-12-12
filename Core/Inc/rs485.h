#pragma once
#include "usart.h"

/* 一次事务的原始接收结果。错误位使用 STM32F1 USART_SR 位定义。 */
typedef struct {
  uint32_t sr, first_sr, errors, stale;
  uint8_t data[10], count;
} RS485_Result;

/* USART1 单主站半双工，调用者负责串行访问。返回发送状态，接收结果见 out。 */
HAL_StatusTypeDef RS485_Exchange(const uint8_t tx[10], uint32_t tx_ms,
                                uint32_t rx_ms, RS485_Result *out);
