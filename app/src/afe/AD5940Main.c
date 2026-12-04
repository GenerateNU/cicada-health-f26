/*!
 *****************************************************************************
 @file:    AD5940Main.c
 @author:  $Author: nxu2 $
 @brief:   Used to control specific application and further process data.
 @version: $Revision: 766 $
 @date:    $Date: 2017-08-21 14:09:35 +0100 (Mon, 21 Aug 2017) $
 -----------------------------------------------------------------------------
Copyright (c) 2017-2019 Analog Devices, Inc. All Rights Reserved.
This software is proprietary to Analog Devices, Inc. and its licensors.
By using this software you agree to the terms of the associated
Analog Devices Software License Agreement.
*****************************************************************************/
#include "ad5940.h"
#include <stdio.h>
#include "string.h"
#include "math.h"
#include "amperometric.h"
#include "ble/storage.h"
#include <zephyr/kernel.h>
#include <zephyr/task_wdt/task_wdt.h>

#define APPBUFF_SIZE        1000
#define RECORD_DURATION_MS  (3 * 60 * 1000)

/* AFE sampling: the AD5940 wakeup timer controls the rate, not the MCU.
 * WUPT counter is 20 bits -> max ~32.7 s at the 32 kHz LFOSC, so keep AMP_ODR_S <= 32. */
#define AMP_ODR_S           30
#define AMP_FIFO_THRESH     1     /* interrupt the MCU after every sample */

/* Expected time between AFE interrupts, and watchdog timeout (two missed batches + margin). */
#define AFE_DATA_INTERVAL_MS (AMP_ODR_S * AMP_FIFO_THRESH * 1000)
#define AFE_WDT_TIMEOUT_MS   (2 * AFE_DATA_INTERVAL_MS + 5000)

BUILD_ASSERT(AMP_ODR_S >= 1 && AMP_ODR_S <= 32, "AMP_ODR_S exceeds AD5940 wakeup timer range");

uint32_t AppBuff[APPBUFF_SIZE];
float LFOSCFreq = 0.0f;

/* It's your choice here how to do with the data. Here is just an example to print them to UART */
int32_t AMPRecordSample(float *pData, uint32_t DataCount)
{
  struct afe_record rec = {
    .type = RECORD_AFE,
  };

  uint32_t time = k_uptime_get_32();

  for (uint32_t i = 0; i < DataCount; i++) {
    rec.timestamp_ms = time;
    rec.current_na = (int)(pData[i] * 1000);

    storage_write(&rec, sizeof(rec));
    printk("t=%u ms  i=%d nA \n", time, (int)(pData[i] * 1000));
  }

  return 0;
}

/* Initialize AD5940 basic blocks like clock */
static int32_t AD5940PlatformCfg(void)
{
  CLKCfg_Type clk_cfg;
  FIFOCfg_Type fifo_cfg;
	SEQCfg_Type seq_cfg;
  AGPIOCfg_Type gpio_cfg;
	LFOSCMeasure_Type LfoscMeasure;

  printk("Before reset - ADIID: 0x%04x\n", (unsigned)AD5940_GetADIID());
  AD5940_HWReset();
  printk("After reset  - ADIID: 0x%04x\n", (unsigned)AD5940_GetADIID());
  AD5940_Initialize();

  printk("ADIID: 0x%04x (expect 0x4144)\n", (unsigned)AD5940_GetADIID());
  printk("CHIPID: 0x%04x (expect 0x5501 or 0x5502)\n", (unsigned)AD5940_GetChipID());
  
  /* Step1. Configure clock */
  clk_cfg.HFOSCEn = bTRUE;
  clk_cfg.HFXTALEn = bFALSE;
  clk_cfg.LFOSCEn = bTRUE;
  clk_cfg.HfOSC32MHzMode = bFALSE;
  clk_cfg.SysClkSrc = SYSCLKSRC_HFOSC;
  clk_cfg.SysClkDiv = SYSCLKDIV_1;
  clk_cfg.ADCCLkSrc = ADCCLKSRC_HFOSC;
  clk_cfg.ADCClkDiv = ADCCLKDIV_1;
  AD5940_CLKCfg(&clk_cfg);
  /* Step2. Configure FIFO and Sequencer*/
  fifo_cfg.FIFOEn = bFALSE;
  fifo_cfg.FIFOMode = FIFOMODE_FIFO;
  fifo_cfg.FIFOSize = FIFOSIZE_4KB;                      /* 4kB for FIFO, The reset 2kB for sequencer */
  fifo_cfg.FIFOSrc = FIFOSRC_DFT;
  fifo_cfg.FIFOThresh = 1;      
  AD5940_FIFOCfg(&fifo_cfg);                             /* Disable to reset FIFO. */
	fifo_cfg.FIFOEn = bTRUE;  
  AD5940_FIFOCfg(&fifo_cfg);                             /* Enable FIFO here */
  /* Configure sequencer and stop it */
  seq_cfg.SeqMemSize = SEQMEMSIZE_2KB;
  seq_cfg.SeqBreakEn = bFALSE;
  seq_cfg.SeqIgnoreEn = bFALSE;
  seq_cfg.SeqCntCRCClr = bTRUE;
  seq_cfg.SeqEnable = bFALSE;
  seq_cfg.SeqWrTimer = 0;
  AD5940_SEQCfg(&seq_cfg);
	
  /* Step3. Interrupt controller */
  AD5940_INTCCfg(AFEINTC_1, AFEINTSRC_ALLINT, bTRUE);           /* Enable all interrupt in Interrupt Controller 1, so we can check INTC flags */
  AD5940_INTCCfg(AFEINTC_0, AFEINTSRC_DATAFIFOTHRESH, bTRUE);   /* Interrupt Controller 0 will control GP0 to generate interrupt to MCU */
  AD5940_INTCClrFlag(AFEINTSRC_ALLINT);
  /* Step4: Reconfigure GPIO */
  gpio_cfg.FuncSet = GP6_SYNC|GP5_SYNC|GP4_SYNC|GP2_SYNC|GP1_SLEEP|GP0_INT;
  gpio_cfg.InputEnSet = 0;
  gpio_cfg.OutputEnSet = AGPIO_Pin0|AGPIO_Pin1|AGPIO_Pin4|AGPIO_Pin5|AGPIO_Pin6|AGPIO_Pin2;
  gpio_cfg.OutVal = 0;
  gpio_cfg.PullEnSet = 0;
  AD5940_AGPIOCfg(&gpio_cfg);
	
  AD5940_SleepKeyCtrlS(SLPKEY_UNLOCK);  /* Allow AFE to enter sleep mode. */
  /* Measure LFOSC frequency */
  LfoscMeasure.CalDuration = 1000.0;  /* 1000ms used for calibration. */
  LfoscMeasure.CalSeqAddr = 0;
  LfoscMeasure.SystemClkFreq = 16000000.0f; /* 16MHz in this firmware. */
  AD5940Err err = AD5940_LFOSCMeasure(&LfoscMeasure, &LFOSCFreq);
  printk("Error: %d \n", (int)err);
  printk("Freq: %d\n", (int)(LFOSCFreq)); 
  return 0;
}

/* !!Change the application parameters here if you want to change it to none-default value */
void AD5940AMPStructInit(void)
{
  AppAMPCfg_Type *pAMPCfg;
  
  AppAMPGetCfg(&pAMPCfg);
	pAMPCfg->WuptClkFreq = LFOSCFreq;
  /* Configure general parameters */
  pAMPCfg->SeqStartAddr = 0;
  pAMPCfg->MaxSeqLen = 512;     /* @todo add checker in function */  
  pAMPCfg->RcalVal = 10000.0;
  pAMPCfg->NumOfData = -1;      /* Never stop until you stop it manually by AppAMPCtrl() function */	
	
	
	/* Configure measurement parameters */
  pAMPCfg->AmpODR = AMP_ODR_S;          /* Time between samples in seconds */
  pAMPCfg->FifoThresh = AMP_FIFO_THRESH; /* Number of measurements before alerting host microcontroller */
	
  pAMPCfg->SensorBias = 0;   			/* Sensor bias voltage between reference and sense electrodes*/
	pAMPCfg->LptiaRtiaSel = LPTIARTIA_100K;
	pAMPCfg->LpTiaRl = LPTIARLOAD_10R;
	pAMPCfg->Vzero = 1100;        		/* Vzero voltage. Voltage on Sense electrode. Unit is mV*/
	
	pAMPCfg->ADCRefVolt = 1.82;		/* Measure voltage on Vref_1V8 pin */
}

void AD5940_Main(void)
{
  uint32_t temp;

  AD5940PlatformCfg();
  AD5940AMPStructInit(); /* Configure your parameters in this function */
  AppAMPInit(AppBuff, APPBUFF_SIZE);    /* Initialize AMP application. Provide a buffer, which is used to store sequencer commands */

  /* Drop any interrupt left over from platform config / LFOSC calibration */
  AD5940_ResetMCUInt();

  /* Watchdog channel: fed only when the AFE delivers data, so a hung AFE or SPI resets the MCU. */
  int wdt_ch = task_wdt_add(AFE_WDT_TIMEOUT_MS, NULL, NULL);
  if (wdt_ch < 0) {
    printk("task_wdt_add failed: %d\n", wdt_ch);
  }

  AppAMPCtrl(AMPCTRL_START, 0);         /* Control AMP measurement to start. Second parameter has no meaning with this command. */

  int64_t end_time = k_uptime_get() + RECORD_DURATION_MS;
  int64_t remaining;

  while ((remaining = end_time - k_uptime_get()) > 0)
  {
    /* Sleep until the AFE interrupts (GP0) or recording time runs out. */
    if (AD5940_WaitMCUInt((int32_t)remaining) != 0) {
      continue;
    }

    AD5940_ClrMCUIntFlag();
    temp = APPBUFF_SIZE;
    AppAMPISR(AppBuff, &temp); /* Deal with it and provide a buffer to store data we got */
    AMPRecordSample((float*)AppBuff, temp);

    if (wdt_ch >= 0) {
      task_wdt_feed(wdt_ch);
    }
  }

  AppAMPCtrl(AMPCTRL_SHUTDOWN, 0);
  AD5940_MCUIntDisable();

  /* Recording done: stop supervising, otherwise we'd reset while waiting on BLE. */
  if (wdt_ch >= 0) {
    task_wdt_delete(wdt_ch);
  }
}
