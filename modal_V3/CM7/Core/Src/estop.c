/**
 ******************************************************************************
 * @file           : estop.c
 * @brief          : Emergency Stop subsystem implementation
 *
 *                   Three independent ESTOP sources with OR-logic:
 *                     1. GPIO physical switch  (ESTOP_SRC_GPIO)
 *                     2. CAN command field      (ESTOP_SRC_CAN_CMD)
 *                     3. CAN communication loss (ESTOP_SRC_CAN_COMM_LOSS)
 *
 *                   When any source is active the relay is energised and
 *                   the motor drive loop is overridden to safe outputs.
 *
 *                   On boot the system starts in comm-loss ESTOP so that
 *                   motors remain safe until the first valid 0x220 or
 *                   0x221 arrives.
 ******************************************************************************
 */

/* Includes ------------------------------------------------------------------*/
#include "estop.h"
#include "canMessages.h"
#include "canSignal.h"
#include "cmsis_os.h"

/* Global state --------------------------------------------------------------*/
EstopState_t estopState;

/* Private functions ---------------------------------------------------------*/

/**
 * @brief  Drive high-side relay via BSS138K MOSFET (active-HIGH EN pin).
 *         3.3 V push-pull exceeds the ~2.5 V gate threshold.
 *           HIGH (3.3 V) → MOSFET on  → relay energised
 *           LOW  (0 V)   → MOSFET off → relay de-energised
 */
static void ESTOP_SetRelay(uint8_t on) {
  HAL_GPIO_WritePin(ESTOP_RELAY2_GPIO_Port, ESTOP_RELAY2_Pin,
                    on ? GPIO_PIN_SET : GPIO_PIN_RESET);
}

/* Exported functions --------------------------------------------------------*/

/**
 * @brief  Initialise ESTOP GPIO pins and internal state.
 *
 *         Pin configuration:
 *           - SW_OUT  : Push-pull output, HIGH (drives 3.3 V through switch)
 *           - SW_IN   : Input with pull-down (reads switch closure)
 *           - RELAY2  : Push-pull output, LOW (relay off until evaluated)
 *
 *         State initialisation:
 *           - ucCommLoss = 1, so system boots in safe ESTOP until first 0x220.
 */
void ESTOP_Init(void) {
  /* Enable GPIO clocks for all three ports (safe to call multiple times) */
  __HAL_RCC_GPIOI_CLK_ENABLE(); /* PI8  — SW_OUT   (CN6 D7) */
  __HAL_RCC_GPIOE_CLK_ENABLE(); /* PE3  — SW_IN    (CN2 D8) */
  __HAL_RCC_GPIOG_CLK_ENABLE(); /* PG3  — RELAY2   (CN6 D2) */

  GPIO_InitTypeDef gpioInit = {0};

  /* --- ESTOP switch output: drive HIGH through the switch --- */
  gpioInit.Pin = ESTOP_SW_OUT_Pin;
  gpioInit.Mode = GPIO_MODE_OUTPUT_PP;
  gpioInit.Pull = GPIO_NOPULL;
  gpioInit.Speed = GPIO_SPEED_FREQ_LOW;
  HAL_GPIO_Init(ESTOP_SW_OUT_GPIO_Port, &gpioInit);
  HAL_GPIO_WritePin(ESTOP_SW_OUT_GPIO_Port, ESTOP_SW_OUT_Pin, GPIO_PIN_SET);

  /* --- ESTOP switch input: pull-down, read closure --- */
  gpioInit.Pin = ESTOP_SW_IN_Pin;
  gpioInit.Mode = GPIO_MODE_INPUT;
  gpioInit.Pull = GPIO_PULLDOWN;
  HAL_GPIO_Init(ESTOP_SW_IN_GPIO_Port, &gpioInit);

  /* --- Relay 2 output: push-pull, start LOW (relay off) ---
   *     High-side relay with BSS138K gate (threshold ~2.5 V).
   *     3.3 V push-pull drives EN directly. */
  gpioInit.Pin = ESTOP_RELAY2_Pin;
  gpioInit.Mode = GPIO_MODE_OUTPUT_PP;
  gpioInit.Pull = GPIO_NOPULL;
  gpioInit.Speed = GPIO_SPEED_FREQ_LOW;
  HAL_GPIO_Init(ESTOP_RELAY2_GPIO_Port, &gpioInit);
  HAL_GPIO_WritePin(ESTOP_RELAY2_GPIO_Port, ESTOP_RELAY2_Pin, GPIO_PIN_RESET);

  /* --- State: boot in comm-loss ESTOP (safe default) ---
   *     Safe until first 0x220 or 0x221 arrives. */
  estopState.ucSourceFlags = ESTOP_SRC_CAN_COMM_LOSS;
  estopState.ucActive = 1;
  estopState.ucCanEstopMode = 0;
  estopState.ulLastRxTick = 0; /* No message received yet */
  estopState.ucCommLoss = 1;
  estopState.ucGpioState = 0;

  /* Evaluate once to drive relay to match initial state */
  ESTOP_Evaluate();
}

/**
 * @brief  Process estopMode from a received 0x220 or 0x221 CAN message.
 *         Called from ISR context.
 *
 *         - Extracts kxCanSignalEstopMode (bits 50-51)
 *         - If estopMode == 1 → set ESTOP_SRC_CAN_CMD
 *         - If estopMode == 0 → clear ESTOP_SRC_CAN_CMD
 *         - Resets the comm timer → clears ESTOP_SRC_CAN_COMM_LOSS
 *         - Calls ESTOP_Evaluate()
 *
 *         Both RC (0x220) and Autonomy (0x221) share the same data format
 *         and both keep the comm timer alive.
 *
 * @param  data  Pointer to 8-byte CAN data payload of 0x220 or 0x221
 */
void ESTOP_ProcessRxMessage(uint8_t *data) {
  /* Extract estopMode field from 0x220 */
  float fEstopMode = canExtract(data, &kxCanSignalEstopMode);
  estopState.ucCanEstopMode = (uint8_t)fEstopMode;

  /* CAN command source */
  if (estopState.ucCanEstopMode == 1) {
    estopState.ucSourceFlags |= ESTOP_SRC_CAN_CMD;
  } else {
    estopState.ucSourceFlags &= ~ESTOP_SRC_CAN_CMD;
  }

  /* Reset comm timer — message received, so comm is alive */
  estopState.ulLastRxTick = osKernelGetTickCount();
  estopState.ucCommLoss = 0;
  estopState.ucSourceFlags &= ~ESTOP_SRC_CAN_COMM_LOSS;

  ESTOP_Evaluate();
}

/**
 * @brief  Check for CAN communication timeout.
 *
 *         If the elapsed time since the last 0x220 or 0x221 exceeds
 *         ESTOP_COMM_TIMEOUT_MS, set the comm-loss source flag.
 *         If a message has arrived since, clear it.
 *
 *         Call from a periodic task (100 ms recommended).
 */
void ESTOP_CheckCommTimeout(void) {
  uint32_t now = osKernelGetTickCount();
  uint32_t elapsed = now - estopState.ulLastRxTick;

  if (elapsed >= ESTOP_COMM_TIMEOUT_MS) {
    estopState.ucCommLoss = 1;
    estopState.ucSourceFlags |= ESTOP_SRC_CAN_COMM_LOSS;
  } else {
    estopState.ucCommLoss = 0;
    estopState.ucSourceFlags &= ~ESTOP_SRC_CAN_COMM_LOSS;
  }

  ESTOP_Evaluate();
}

/**
 * @brief  Read the physical ESTOP switch and update source flag.
 *
 *         Normally-closed (fail-safe) logic:
 *           Wire connected → input HIGH → normal operation (no ESTOP)
 *           Wire broken    → input LOW  → ESTOP triggered
 *
 *         Call from a periodic task (100 ms recommended).
 */
void ESTOP_CheckGpioSwitch(void) {
  GPIO_PinState pin = HAL_GPIO_ReadPin(ESTOP_SW_IN_GPIO_Port, ESTOP_SW_IN_Pin);

  if (pin == GPIO_PIN_RESET) {
    /* Wire open / switch pressed → ESTOP */
    estopState.ucGpioState = 1;
    estopState.ucSourceFlags |= ESTOP_SRC_GPIO;
  } else {
    /* Wire connected / switch closed → normal */
    estopState.ucGpioState = 0;
    estopState.ucSourceFlags &= ~ESTOP_SRC_GPIO;
  }

  ESTOP_Evaluate();
}

/**
 * @brief  OR-logic evaluation of all ESTOP sources.
 *
 *         If ANY source flag is set → ESTOP active, relay energised.
 *         If ALL sources clear     → ESTOP inactive, relay de-energised.
 */
void ESTOP_Evaluate(void) {
  if (estopState.ucSourceFlags != ESTOP_SRC_NONE) {
    estopState.ucActive = 1;
    ESTOP_SetRelay(0); /* ESTOP active → relay OFF → phase lock engaged */
  } else {
    estopState.ucActive = 0;
    ESTOP_SetRelay(1); /* Normal operation → relay ON → phase lock released */
  }
}

/**
 * @brief  Returns 1 if ESTOP is currently active, 0 otherwise.
 */
uint8_t ESTOP_IsActive(void) { return estopState.ucActive; }

/**
 * @brief  Returns the current ESTOP source-flag bitmask.
 */
uint8_t ESTOP_GetSourceFlags(void) { return estopState.ucSourceFlags; }
