/**
 ******************************************************************************
 * @file           : canTx.c
 * @brief          : CAN transmit helper with FIFO-full retry (FDCAN)
 ******************************************************************************
 */

/* Includes ------------------------------------------------------------------*/
#include "canTx.h"
#include "cmsis_os.h"

/* Exported functions --------------------------------------------------------*/

/**
 * @brief  Transmit a CAN frame with retry on TX FIFO full.
 */
HAL_StatusTypeDef CAN_TransmitRetry(FDCAN_HandleTypeDef *hfdcan,
                                    FDCAN_TxHeaderTypeDef *pHeader,
                                    uint8_t *pData) {

  for (uint8_t attempt = 0; attempt < CAN_TX_MAX_RETRIES; attempt++) {
    HAL_StatusTypeDef status =
        HAL_FDCAN_AddMessageToTxFifoQ(hfdcan, pHeader, pData);

    if (status == HAL_OK) {
      return HAL_OK;
    }

    /* HAL_ERROR means a peripheral issue (not just FIFO full) */
    if (status == HAL_ERROR) {
      /* Check if FIFO full bit is set (use & not == because HAL accumulates
       * error flags with |= — other bits may also be set) */
      if (hfdcan->ErrorCode & HAL_FDCAN_ERROR_FIFO_FULL) {
        /* Clear the FIFO full flag so it doesn't persist */
        hfdcan->ErrorCode &= ~HAL_FDCAN_ERROR_FIFO_FULL;
        /* FIFO full — wait and retry */
        osDelay(CAN_TX_RETRY_DELAY_MS);
        continue;
      }
      /* Other HAL error — no point retrying */
      return HAL_ERROR;
    }

    /* Any other status — wait and retry */
    osDelay(CAN_TX_RETRY_DELAY_MS);
  }

  /* All retries exhausted, FIFO still full */
  return HAL_BUSY;
}
