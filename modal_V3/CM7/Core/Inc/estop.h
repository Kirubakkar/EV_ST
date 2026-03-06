/**
 ******************************************************************************
 * @file           : estop.h
 * @brief          : Emergency Stop subsystem header
 *
 *                   3-source ESTOP: GPIO switch, CAN command, CAN comm loss.
 *                   OR-logic across all sources (any active = ESTOP active).
 ******************************************************************************
 */

#ifndef __ESTOP_H
#define __ESTOP_H

#ifdef __cplusplus
extern "C" {
#endif

/* Includes ------------------------------------------------------------------*/
#include "main.h"
#include <stdint.h>

/******************************************************************************
 * GPIO Pin Configuration — STM32H745I-DISCO Arduino headers CN2 / CN6
 *
 *   ESTOP_SW_OUT  — CN6 pin 8  (D7)  PI8   Output, drives 3.3 V through switch
 *   ESTOP_SW_IN   — CN2 pin 1  (D8)  PE3   Input with pull-down, reads closure
 *   ESTOP_RELAY2  — CN6 pin 3  (D2)  PG3   Output, drives phase-lock relay
 *****************************************************************************/
#define ESTOP_SW_OUT_GPIO_Port  GPIOI
#define ESTOP_SW_OUT_Pin        GPIO_PIN_8   /* CN6 D7 — PI8 */

#define ESTOP_SW_IN_GPIO_Port   GPIOE
#define ESTOP_SW_IN_Pin         GPIO_PIN_3   /* CN2 D8 — PE3 */

#define ESTOP_RELAY2_GPIO_Port  GPIOG
#define ESTOP_RELAY2_Pin        GPIO_PIN_3   /* CN6 D2 — PG3 */

/******************************************************************************
 * Timing
 *****************************************************************************/
#define ESTOP_COMM_TIMEOUT_MS   500   /* No 0x220/0x221 for this long → comm loss */

/******************************************************************************
 * Source flags (bitmask)
 *****************************************************************************/
#define ESTOP_SRC_NONE          0x00
#define ESTOP_SRC_GPIO          0x01  /* Physical switch closed             */
#define ESTOP_SRC_CAN_CMD       0x02  /* estopMode == 1 in 0x220           */
#define ESTOP_SRC_CAN_COMM_LOSS 0x04  /* No 0x220/0x221 within timeout     */

/******************************************************************************
 * State structure
 *****************************************************************************/
typedef struct {
  volatile uint8_t  ucSourceFlags;   /* OR of ESTOP_SRC_* bits             */
  volatile uint8_t  ucActive;        /* 1 = ESTOP active, 0 = normal       */
  volatile uint8_t  ucCanEstopMode;  /* Last estopMode value from 0x220    */
  volatile uint32_t ulLastRxTick;    /* osKernelGetTickCount of last 0x220/0x221 */
  volatile uint8_t  ucCommLoss;      /* 1 = comm lost                      */
  volatile uint8_t  ucGpioState;     /* 1 = switch closed (ESTOP pressed)  */
} EstopState_t;

/******************************************************************************
 * Exported Variables
 *****************************************************************************/
extern EstopState_t estopState;

/******************************************************************************
 * Exported Functions
 *****************************************************************************/

/**
 * @brief  Initialise ESTOP GPIO pins and state.
 *         Boots into comm-loss ESTOP (safe until first 0x220 arrives).
 *         Must be called before RTOS scheduler starts or from a task.
 */
void ESTOP_Init(void);

/**
 * @brief  Process the CAN estopMode field from a received 0x220 or 0x221 message.
 *         Called from ISR context (HAL_FDCAN_RxFifo0Callback).
 *         Both RC (0x220) and Autonomy (0x221) share the same data format
 *         and both reset the comm timer to prevent comm-loss ESTOP.
 * @param  data  Pointer to 8-byte CAN data payload
 */
void ESTOP_ProcessRxMessage(uint8_t *data);

/**
 * @brief  Check for CAN communication timeout (no 0x220/0x221 within deadline).
 *         Call periodically from a task (e.g. every 100 ms).
 */
void ESTOP_CheckCommTimeout(void);

/**
 * @brief  Read the physical ESTOP switch GPIO input.
 *         Call periodically from a task (e.g. every 100 ms).
 */
void ESTOP_CheckGpioSwitch(void);

/**
 * @brief  Evaluate all sources and update the combined ESTOP state.
 *         Drives the relay output accordingly.
 */
void ESTOP_Evaluate(void);

/**
 * @brief  Returns 1 if ESTOP is currently active, 0 otherwise.
 */
uint8_t ESTOP_IsActive(void);

/**
 * @brief  Returns the current source-flag bitmask (ESTOP_SRC_*).
 */
uint8_t ESTOP_GetSourceFlags(void);

#ifdef __cplusplus
}
#endif

#endif /* __ESTOP_H */
