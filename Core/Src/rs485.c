#include "rs485.h"

#define RX_ERRORS (USART_SR_PE | USART_SR_FE | USART_SR_NE | USART_SR_ORE)

/* 发送前按 SR、DR 顺序清除残留。收满十字节立即返回。 */
HAL_StatusTypeDef RS485_Exchange(const uint8_t tx[10], uint32_t tx_ms,
                                uint32_t rx_ms, RS485_Result *out)
{
  *out = (RS485_Result){0};
  for (unsigned i = 0; i < 32; ++i) {
    uint32_t sr = USART1->SR;
    if (!(sr & (USART_SR_RXNE | RX_ERRORS))) break;
    if (sr & USART_SR_RXNE) ++out->stale;
    out->errors |= sr & RX_ERRORS;
    (void)USART1->DR;
  }
  HAL_GPIO_WritePin(RS485_EN_GPIO_Port, RS485_EN_Pin, GPIO_PIN_SET);
  /* F1 HAL 阻塞发送成功前已等到 TC，立即释放线路。 */
  HAL_StatusTypeDef status = HAL_UART_Transmit(&huart1, tx, 10, tx_ms);
  HAL_GPIO_WritePin(RS485_EN_GPIO_Port, RS485_EN_Pin, GPIO_PIN_RESET);
  if (status != HAL_OK) return status;
  uint32_t start = HAL_GetTick(), last = start;
  while (HAL_GetTick() - start < rx_ms) {
    uint32_t sr = USART1->SR;
    out->sr = sr;
    out->errors |= sr & RX_ERRORS;
    if (sr & USART_SR_RXNE) {
      uint8_t byte = (uint8_t)USART1->DR;
      if (!out->count) out->first_sr = sr;
      out->data[out->count++] = byte;
      if (out->count == sizeof(out->data)) break;
      last = HAL_GetTick();
    } else if (sr & RX_ERRORS) {
      (void)USART1->DR;
    } else if (out->count && HAL_GetTick() - last >= 3U) {
      break;
    }
  }
  return status;
}
