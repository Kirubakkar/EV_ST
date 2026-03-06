/**
 ******************************************************************************
 * @file           : vcu.c
 * @brief          : VCU application implementation (FDCAN port)
 ******************************************************************************
 */

/* Includes ------------------------------------------------------------------*/
#include "vcu.h"
#include "asi.h"
#include "canMessages.h"
#include "canOpen.h"
#include "canSignal.h"
#include "canTx.h"
#include "cmsis_os.h"
#include "estop.h"
#include "steering.h"
#include <string.h>

/* External variables --------------------------------------------------------*/
extern FDCAN_HandleTypeDef hfdcan1;

/* Private variables ---------------------------------------------------------*/
static osThreadId_t telems100msTaskHandle;
static osThreadId_t telems1000msTaskHandle;

/* Extracted signals from CmdDrive RC (0x220) — written from ISR, read from tasks */
static volatile float vcuSteerAngle = 0.0f;
static volatile float vcuAped = 0.0f;
static volatile float vcuPrnd = 0.0f;
static volatile float vcuBped = 0.0f;

/* Extracted signals from CmdDrive Autonomy (0x221) — same format as 0x220 */
static volatile float autoSteerAngle = 0.0f;
static volatile float autoAped = 0.0f;
static volatile float autoPrnd = 0.0f;
static volatile float autoBped = 0.0f;

/* Drive source selection: RC (0x220) takes priority over Autonomy (0x221).
 * When RC is active (received within timeout), its data is used exclusively.
 * When RC times out, autonomy data is used instead. */
static volatile uint32_t ulLastRcTick = 0;
static volatile uint8_t ucRcActive = 0;

/* Drive command state */
#define ASI_MAX_MOTOR_CURRENT 100.0f
#define ASI_MAX_REGEN_CURRENT 100.0f

static float remoteState = 0.0f;
static float speedRegulatorMode = 0.0f;
static float throttleCmdFR = 0.0f;
static float throttleCmdFL = 0.0f;
static float throttleCmdRR = 0.0f;
static float throttleCmdRL = 0.0f;
static float speedCommand = 0.0f;
static float regenTorque = 0.0f;

static const osThreadAttr_t telems100msTask_attributes = {
    .name = "vTaskTelems100ms",
    .stack_size = 256 * 4,
    .priority = (osPriority_t)osPriorityNormal,
};

static const osThreadAttr_t telems1000msTask_attributes = {
    .name = "vTaskTelems1000ms",
    .stack_size = 256 * 4,
    .priority = (osPriority_t)osPriorityNormal,
};

/* Private function prototypes -----------------------------------------------*/
static void vTaskTelems100ms(void *argument);
static void vTaskTelems1000ms(void *argument);
static void sendDriveData(void);
static void processDriveCommand(void);
static void sendAsiNodeCmd(uint8_t nodeId, float throttleCmd, float speedCmd);
static void sendAsiCmd(void);
static void sendEstopStatus(void);
static void sendFaultReport(void);

/* Exported functions --------------------------------------------------------*/

/**
 * @brief  Initialize VCU - runs steering homing sequence.
 *         Must be called from a FreeRTOS task context (uses osDelay).
 */
void initVCU(void) {
  /* Initialize steering subsystem (homing sequence) */
  if (initSteering() == 0) {

    asiInit();
    initTelems();
  }
}

/**
 * @brief  Process incoming CAN messages for VCU.
 *         Called from ISR context (HAL_FDCAN_RxFifo0Callback).
 * @param  stdId  Standard CAN ID
 * @param  data   Pointer to data bytes
 * @param  dlc    Data length code
 */
void VCU_ProcessRxMessage(uint32_t stdId, uint8_t *data, uint8_t dlc) {
  (void)dlc;

  if (stdId == CAN_ID_CMD_DRIVE) {
    float rawAngle = canExtract(data, &kxCanSignalSteerAng);
    if (rawAngle > 35.0f) {
      rawAngle = 35.0f;
    } else if (rawAngle < -35.0f) {
      rawAngle = -35.0f;
    }
    vcuSteerAngle = rawAngle;
    vcuAped = canExtract(data, &kxCanSignalAped);
    vcuPrnd = canExtract(data, &kxCanSignalPrnd);
    vcuBped = canExtract(data, &kxCanSignalBped);

    /* Mark RC as active source */
    ulLastRcTick = osKernelGetTickCount();
    ucRcActive = 1;

    /* Process ESTOP fields from 0x220 (resets comm timer, reads estopMode) */
    ESTOP_ProcessRxMessage(data);
  }

  if (stdId == CAN_ID_CMD_DRIVE_AUTONOMY) {
    /* Autonomy drive command (0x221) — same format as 0x220 */
    float rawAngle = canExtract(data, &kxCanSignalSteerAng);
    if (rawAngle > 35.0f) {
      rawAngle = 35.0f;
    } else if (rawAngle < -35.0f) {
      rawAngle = -35.0f;
    }
    autoSteerAngle = rawAngle;
    autoAped = canExtract(data, &kxCanSignalAped);
    autoPrnd = canExtract(data, &kxCanSignalPrnd);
    autoBped = canExtract(data, &kxCanSignalBped);

    /* 0x221 also resets ESTOP comm timer — prevents comm-loss ESTOP
     * when operating under autonomy without RC */
    ESTOP_ProcessRxMessage(data);
  }

  /* ASI heartbeat messages (0x238-0x23B) */
  asiProcessHeartbeat(stdId, data);
}

/**
 * @brief  Initialize telemetry - creates periodic telemetry tasks.
 *         Must be called from a FreeRTOS task context.
 */
void initTelems(void) {
  telems100msTaskHandle =
      osThreadNew(vTaskTelems100ms, NULL, &telems100msTask_attributes);

  telems1000msTaskHandle =
      osThreadNew(vTaskTelems1000ms, NULL, &telems1000msTask_attributes);
}

/* Private functions ---------------------------------------------------------*/

/**
 * @brief  Telemetry task - runs every 100ms.
 */
static void vTaskTelems100ms(void *argument) {
  (void)argument;

  for (;;) {
    /* ESTOP checks — run before drive command processing */
    ESTOP_CheckGpioSwitch();
    ESTOP_CheckCommTimeout();

    processDriveCommand();

    /* Send steering angle from active source (RC priority over autonomy) */
    uint32_t ulNow = osKernelGetTickCount();
    float fSteerCmd;
    if (ucRcActive && (ulNow - ulLastRcTick) < ESTOP_COMM_TIMEOUT_MS) {
      fSteerCmd = vcuSteerAngle;
    } else {
      fSteerCmd = autoSteerAngle;
    }
    sendPosition(fSteerCmd);

    osDelay(100);
  }
}

/**
 * @brief  Telemetry task - runs every 1000ms.
 */
static void vTaskTelems1000ms(void *argument) {
  (void)argument;

  for (;;) {
    asiCheckCommLoss();
    sendDriveData();
    sendEstopStatus();
    sendFaultReport();

    osDelay(1000);
  }
}

/**
 * @brief  Extract signals from received CmdDrive (0x220) and
 *         transmit them as DriveData (0x240).
 */
static void sendDriveData(void) {
  uint8_t txBuf[8] = {0};

  /* Report active source data (RC takes priority over autonomy) */
  uint32_t ulNow = osKernelGetTickCount();
  float fReportSteer, fReportAped, fReportPrnd;
  if (ucRcActive && (ulNow - ulLastRcTick) < ESTOP_COMM_TIMEOUT_MS) {
    fReportSteer = vcuSteerAngle;
    fReportAped = vcuAped;
    fReportPrnd = vcuPrnd;
  } else {
    fReportSteer = autoSteerAngle;
    fReportAped = autoAped;
    fReportPrnd = autoPrnd;
  }

  /* Pack active-source signals into TX buffer */
  canPack(txBuf, &kxCanSignalSteerAng, fReportSteer);
  canPack(txBuf, &kxCanSignalAped, fReportAped);
  canPack(txBuf, &kxCanSignalPrnd, fReportPrnd);

  /* Transmit on CAN */
  FDCAN_TxHeaderTypeDef txHeader;

  txHeader.Identifier = CAN_ID_DATA_DRIVE;
  txHeader.IdType = FDCAN_STANDARD_ID;
  txHeader.TxFrameType = FDCAN_DATA_FRAME;
  txHeader.DataLength = FDCAN_DLC_BYTES_8;
  txHeader.ErrorStateIndicator = FDCAN_ESI_ACTIVE;
  txHeader.BitRateSwitch = FDCAN_BRS_OFF;
  txHeader.FDFormat = FDCAN_CLASSIC_CAN;
  txHeader.TxEventFifoControl = FDCAN_NO_TX_EVENTS;
  txHeader.MessageMarker = 0;

  CAN_TransmitRetry(&hfdcan1, &txHeader, txBuf);
}

/**
 * @brief  Send state and command messages to a single ASI motor node.
 * @param  nodeId      CANopen node ID
 * @param  throttleCmd Throttle command for this node
 * @param  speedCmd    Speed command for this node
 */
static void sendAsiNodeCmd(uint8_t nodeId, float throttleCmd, float speedCmd) {
  FDCAN_TxHeaderTypeDef txHeader;

  /* --- State message (DLC 4) --- */
  uint8_t stateData[8] = {0};

  canPack(stateData, &kxCanSignalAsiState, remoteState);
  canPack(stateData, &kxCanSignalAsiSpeedMode, speedRegulatorMode);

  txHeader.Identifier = nodeId + ASI_CAN_ID_OFFSET_STATE;
  txHeader.IdType = FDCAN_STANDARD_ID;
  txHeader.TxFrameType = FDCAN_DATA_FRAME;
  txHeader.DataLength = FDCAN_DLC_BYTES_4;
  txHeader.ErrorStateIndicator = FDCAN_ESI_ACTIVE;
  txHeader.BitRateSwitch = FDCAN_BRS_OFF;
  txHeader.FDFormat = FDCAN_CLASSIC_CAN;
  txHeader.TxEventFifoControl = FDCAN_NO_TX_EVENTS;
  txHeader.MessageMarker = 0;

  CAN_TransmitRetry(&hfdcan1, &txHeader, stateData);
  uint16_t val16 = (uint16_t)regenTorque;
  SDO_Write(&hfdcan1, nodeId, xODEntryMaximumBrakingTorque, (uint8_t *)&val16);

  /* --- Command message (DLC 8) --- */
  uint8_t cmdData[8] = {0};

  canPack(cmdData, &kxCanSignalAsiMaxMotorCurrent, ASI_MAX_MOTOR_CURRENT);
  canPack(cmdData, &kxCanSignalAsiMaxBrakeCurrent, ASI_MAX_REGEN_CURRENT);
  canPack(cmdData, &kxCanSignalAsiTorqueCommand, throttleCmd);
  canPack(cmdData, &kxCanSignalAsiSpeedCommand, speedCmd);

  txHeader.Identifier = nodeId + ASI_CAN_ID_OFFSET_DRIVE;
  txHeader.DataLength = FDCAN_DLC_BYTES_8;

  CAN_TransmitRetry(&hfdcan1, &txHeader, cmdData);
}

/**
 * @brief  Send ASI commands to all 4 motor nodes.
 */
static void sendAsiCmd(void) {
  sendAsiNodeCmd(ASI_NODE_FR, throttleCmdFR, speedCommand);
  sendAsiNodeCmd(ASI_NODE_FL, throttleCmdFL, speedCommand);
  sendAsiNodeCmd(ASI_NODE_RR, throttleCmdRR, speedCommand);
  sendAsiNodeCmd(ASI_NODE_RL, throttleCmdRL, speedCommand);
}

/**
 * @brief  Send ESTOP status on CAN ID 0x204 (FAULT_GEN) — 1000ms rate.
 *
 *         Byte 0, bit layout:
 *           Bit 0: ESTOP active  (OR of all sources)
 *           Bit 1: Source — CAN comm loss
 *           Bit 2: Source — GPIO switch
 *           Bit 3: Source — CAN command (estopMode==1)
 */
static void sendEstopStatus(void) {
  uint8_t txBuf[8] = {0};

  uint8_t flags = ESTOP_GetSourceFlags();

  canPack(txBuf, &kxCanSignalEstopCmd,
          (float)ESTOP_IsActive());
  canPack(txBuf, &kxCanSignalEstopCommFrameUser,
          (float)((flags & ESTOP_SRC_CAN_COMM_LOSS) ? 1 : 0));
  canPack(txBuf, &kxCanSignalEstopTrig,
          (float)((flags & ESTOP_SRC_GPIO) ? 1 : 0));
  canPack(txBuf, &kxCanSignalEstopCanCmd,
          (float)((flags & ESTOP_SRC_CAN_CMD) ? 1 : 0));

  FDCAN_TxHeaderTypeDef txHeader;

  txHeader.Identifier = CAN_ID_FAULT_GEN;
  txHeader.IdType = FDCAN_STANDARD_ID;
  txHeader.TxFrameType = FDCAN_DATA_FRAME;
  txHeader.DataLength = FDCAN_DLC_BYTES_8;
  txHeader.ErrorStateIndicator = FDCAN_ESI_ACTIVE;
  txHeader.BitRateSwitch = FDCAN_BRS_OFF;
  txHeader.FDFormat = FDCAN_CLASSIC_CAN;
  txHeader.TxEventFifoControl = FDCAN_NO_TX_EVENTS;
  txHeader.MessageMarker = 0;

  CAN_TransmitRetry(&hfdcan1, &txHeader, txBuf);
}

/**
 * @brief  Send fault report on CAN ID 0x201 (FAULT_AXLE) — 1000ms rate.
 *         Packs per-node ASI CommLoss flags.
 */
static void sendFaultReport(void) {
  uint8_t txBuf[8] = {0};

  /* Pack ASI CommLoss flags */
  canPack(txBuf, &kxCanSignalFaultCommMotorFr,
          (float)asiHeartbeat[ASI_NODE_INDEX_FR].ucCommLoss);
  canPack(txBuf, &kxCanSignalFaultCommMotorFl,
          (float)asiHeartbeat[ASI_NODE_INDEX_FL].ucCommLoss);
  canPack(txBuf, &kxCanSignalFaultCommMotorRr,
          (float)asiHeartbeat[ASI_NODE_INDEX_RR].ucCommLoss);
  canPack(txBuf, &kxCanSignalFaultCommMotorRl,
          (float)asiHeartbeat[ASI_NODE_INDEX_RL].ucCommLoss);

  FDCAN_TxHeaderTypeDef txHeader;

  txHeader.Identifier = CAN_ID_FAULT_AXLE;
  txHeader.IdType = FDCAN_STANDARD_ID;
  txHeader.TxFrameType = FDCAN_DATA_FRAME;
  txHeader.DataLength = FDCAN_DLC_BYTES_8;
  txHeader.ErrorStateIndicator = FDCAN_ESI_ACTIVE;
  txHeader.BitRateSwitch = FDCAN_BRS_OFF;
  txHeader.FDFormat = FDCAN_CLASSIC_CAN;
  txHeader.TxEventFifoControl = FDCAN_NO_TX_EVENTS;
  txHeader.MessageMarker = 0;

  CAN_TransmitRetry(&hfdcan1, &txHeader, txBuf);
}

/**
 * @brief  Process drive command from received 0x220 message.
 *         Determines remote state, speed regulator mode, and per-wheel
 *         throttle commands based on PRND and accelerator pedal.
 */
static void processDriveCommand(void) {

  /* ---- ESTOP override (REQ-ESTOP-003b/c) ----
   * When ESTOP is active: force motors OFF with zero throttle/speed,
   * send the safe commands, and skip normal PRND / steering logic. */
  if (ESTOP_IsActive()) {
    remoteState = (float)ASI_REMOTE_STATE_OFF;
    speedRegulatorMode = 0.0f;
    throttleCmdFR = 0.0f;
    throttleCmdFL = 0.0f;
    throttleCmdRR = 0.0f;
    throttleCmdRL = 0.0f;
    speedCommand = 0.0f;
    regenTorque = 0.0f;
    sendAsiCmd(); // Still send safe commands to motors every cycle
    return;       // Skip steering and normal PRND logic
  }

  /* ---- Drive source selection ----
   * RC (0x220) takes priority over Autonomy (0x221).
   * If RC was received within ESTOP_COMM_TIMEOUT_MS, use RC data.
   * Otherwise fall back to autonomy data. */
  float fAccelPedal;
  float fBrakePedal;
  uint8_t ucPrnd;

  uint32_t ulNow = osKernelGetTickCount();
  if (ucRcActive && (ulNow - ulLastRcTick) < ESTOP_COMM_TIMEOUT_MS) {
    /* RC active — use RC data */
    fAccelPedal = vcuAped;
    fBrakePedal = vcuBped;
    ucPrnd = (uint8_t)vcuPrnd;
  } else {
    /* RC inactive — fall back to autonomy data */
    ucRcActive = 0;
    fAccelPedal = autoAped;
    fBrakePedal = autoBped;
    ucPrnd = (uint8_t)autoPrnd;
  }

  float fRightMultiplier = -1.0f;
  float fLeftMultiplier = 1.0f;

  regenTorque = fBrakePedal;

  switch (ucPrnd) {
  case DRIVE_PRND_PARK:
    fAccelPedal = 0.0f;
    speedCommand = fAccelPedal;
    remoteState = 2.0f;
    speedRegulatorMode = 0.0f;
    break;

  case DRIVE_PRND_REVERSE:
    if (fBrakePedal != 0.0f) {
      remoteState = 2.0f;
      speedRegulatorMode = 0.0f;
      fAccelPedal = 0.0f;
      speedCommand = fAccelPedal;
    } else {
      fAccelPedal = -1.0f * fAccelPedal;
      speedCommand = fAccelPedal;
      remoteState = 2.0f;
      speedRegulatorMode = 2.0f;
    }
    break;

  case DRIVE_PRND_NEUTRAL:
    fAccelPedal = 0.0f;
    speedCommand = fAccelPedal;
    remoteState = 1.0f;
    speedRegulatorMode = 0.0f;
    break;

  case DRIVE_PRND_DRIVE:
    if (fBrakePedal != 0.0f) {
      remoteState = 2.0f;
      speedRegulatorMode = 0.0f;
      fAccelPedal = 0.0f;
      speedCommand = fAccelPedal;
    } else {
      remoteState = 2.0f;
      speedRegulatorMode = 2.0f;
      fAccelPedal = vcuAped;
      speedCommand = fAccelPedal;
    }
    break;

  default:
    break;
  }

  throttleCmdFR = fRightMultiplier * fAccelPedal;
  throttleCmdFL = fLeftMultiplier * fAccelPedal;
  throttleCmdRR = fRightMultiplier * fAccelPedal;
  throttleCmdRL = fLeftMultiplier * fAccelPedal;

  sendAsiCmd();
}
