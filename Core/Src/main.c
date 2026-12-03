/* USER CODE BEGIN Header */
/**
 ******************************************************************************
 * @file           : main.c
 * @brief          : Main program body
 ******************************************************************************
 * @attention
 *
 * Copyright (c) 2026 STMicroelectronics.
 * All rights reserved.
 *
 * This software is licensed under terms that can be found in the LICENSE file
 * in the root directory of this software component.
 * If no LICENSE file comes with this software, it is provided AS-IS.
 *
 ******************************************************************************
 */
/* USER CODE END Header */
/* Includes ------------------------------------------------------------------*/
#include "main.h"
#include "cmsis_os.h"
#include "lwip.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */
#include "lwip/netif.h"
#include "berps_task.h"
#include "berps_status.h"
#include "berps_bench.h"
#if BERPS_BENCH
/* Bench build only. Compiled in here rather than added to the generated
   subdir.mk files under Debug/, which CubeIDE owns and regenerates. */
#include "berps_bench.c"
#endif
#if BERPS_CAMERA
/* Camera build only; same reason as berps_bench.c: the generated subdir.mk
   does not list berps_camera.c, so the camera image compiles it from here. */
#include "berps_camera.c"
#endif
#include "udp_sync.h"          /* udp_sync_worker + the sender's sync getters */
#include "berps_epoch_plane.h" /* berps_epoch_plane_task */
#include "berps_membership.h"    /* rejection counters for the :9000 line */
#include "berps_announce_fifo.h" /* arrival-FIFO drop counter */
#include "berps_camera.h"      /* bonus track: OV5640 bring-up, inert unless BERPS_CAMERA=1 */

#include <stdio.h>

extern struct netif gnetif;

/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN PTD */

/* USER CODE END PTD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */
/**
 * @brief FreeRTOS stack-overflow trap: parks the core with the culprit named.
 *
 * With configCHECK_FOR_STACK_OVERFLOW=2 the kernel calls this on detection;
 * suspend the debugger here and read pcTaskName.
 */
void vApplicationStackOverflowHook(TaskHandle_t xTask, char *pcTaskName)
{
  (void)xTask;
  (void)pcTaskName;
  __disable_irq();
  for (;;)
  {
  }
}

/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/
/* USER CODE BEGIN PM */

#define UDP_LOG 1
#define BERPS_STATUS_ENABLE 1 /* introspection endpoint (:3192 + UART 's') */
/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/

TIM_HandleTypeDef htim2;

UART_HandleTypeDef huart2;

PCD_HandleTypeDef hpcd_USB_OTG_FS;

osThreadId defaultTaskHandle;
/* USER CODE BEGIN PV */
osThreadId berpsTaskHandle;
osMessageQId appToBerpsQueueHandle;
osMessageQId berpsToAppQueueHandle;
osMutexId g_uart_mutex_id = NULL;
osMutexDef(uartMutex);

/* USER CODE END PV */

/* Private function prototypes -----------------------------------------------*/
void SystemClock_Config(void);
static void MPU_Config(void);
static void MX_GPIO_Init(void);
static void MX_USB_OTG_FS_PCD_Init(void);
static void MX_USART2_UART_Init(void);
static void MX_TIM2_Init(void);
void StartDefaultTask(void const * argument);

/* USER CODE BEGIN PFP */
static void berps_log_task(void const *argument); /* :9000 printer, defined after main() */
/* USER CODE END PFP */

/* Private user code ---------------------------------------------------------*/
/* USER CODE BEGIN 0 */

#if BERPS_DWT_PROBE
volatile uint32_t g_dwt_gate = 0U;
volatile uint32_t g_dwt_pkts = 0U;
volatile uint32_t g_dwt_llo = 0U;
volatile uint64_t g_dwt_tot_cy = 0U;
volatile uint64_t g_dwt_llo_cy = 0U;
volatile uint64_t g_dwt_hal_cy = 0U;
volatile uint64_t g_dwt_tx_cy = 0U;

#endif

#if BERPS_USER_TASK
/* Stand-in for user code: see BERPS_USER_TASK in berps_protocol.h. Every counter
   is a single 32-bit word written only by the user task, so the printer, which
   preempts it, never reads a torn value. Microseconds, cumulative since the
   task started (wraps after 71 min; the reader differences modulo 2^32), except
   gmax, which the printer clears: it is the longest lock-out since the last line. */
#define BERPS_USER_GAP_BINS 10U
static const uint32_t k_user_gap_edge_us[BERPS_USER_GAP_BINS - 1U] = {
    10U, 50U, 100U, 250U, 500U, 1000U, 2000U, 4000U, 8000U};
static volatile uint32_t g_user_run_us = 0U;     /* CPU time the task had */
static volatile uint32_t g_user_gap_us = 0U;     /* time it was locked out */
static volatile uint32_t g_user_gaps = 0U;       /* lock-outs */
static volatile uint32_t g_user_gap_max_us = 0U; /* longest lock-out since the last line */
static volatile uint32_t g_user_gap_bin[BERPS_USER_GAP_BINS];

/**
 * @brief Stand-in for user code: spins at the lowest priority and books its own CPU time.
 *
 * Reads the DWT cycle counter in a tight loop. Two consecutive reads less than
 * 1 us apart mean the loop ran undisturbed, and the difference is booked as the
 * task's own time. Anything longer means an interrupt or another task had the
 * core in between: the difference is booked as a lock-out, counted, put into a
 * histogram (<10 <50 <100 <250 <500 <1000 <2000 <4000 <8000 >=8000 us) and
 * compared against the running maximum. One undisturbed iteration is a few dozen
 * cycles with the caches on, far below the 216 cycles of 1 us, and no handler
 * returns in under 1 us, so the threshold separates the two cleanly. Sub-us
 * remainders are carried, so neither total drifts. Never blocks and never
 * returns; a lock-out longer than 2^32 cycles (19.9 s at 216 MHz) would be
 * mis-measured and does not occur.
 *
 * @param argument unused.
 */
static void berps_user_task(void const *argument)
{
  (void)argument;
  const uint32_t cy_per_us = SystemCoreClock / 1000000UL;
  uint32_t last = DWT->CYCCNT;
  uint32_t run_rem = 0U;
  uint32_t gap_rem = 0U;

  for (;;)
  {
    uint32_t now = DWT->CYCCNT;
    uint32_t d = now - last;
    last = now;
    if (d < cy_per_us)
    {
      run_rem += d;
      if (run_rem >= cy_per_us)
      {
        run_rem -= cy_per_us;
        g_user_run_us++;
      }
    }
    else
    {
      uint32_t us = d / cy_per_us;
      uint32_t booked = us;
      uint32_t bin = 0U;
      gap_rem += d - (us * cy_per_us);
      if (gap_rem >= cy_per_us)
      {
        gap_rem -= cy_per_us;
        booked++;
      }
      g_user_gap_us += booked;
      g_user_gaps++;
      if (us > g_user_gap_max_us)
      {
        g_user_gap_max_us = us;
      }
      while ((bin < (BERPS_USER_GAP_BINS - 1U)) && (us >= k_user_gap_edge_us[bin]))
      {
        bin++;
      }
      g_user_gap_bin[bin]++;
      /* the bookkeeping above is this task's own time, and at -O0 it can pass
         1 us: book it as such instead of letting it show up as the next gap */
      now = DWT->CYCCNT;
      run_rem += now - last;
      last = now;
      while (run_rem >= cy_per_us)
      {
        run_rem -= cy_per_us;
        g_user_run_us++;
      }
    }
  }
}
#endif

/* USER CODE END 0 */

/**
  * @brief  The application entry point.
  * @retval int
  */
int main(void)
{

  /* USER CODE BEGIN 1 */

#if BERPS_DWT_PROBE || BERPS_WAKE_PROBE || BERPS_USER_TASK
  /* 4.6 ns resolution at 216 MHz. TRCENA gates the whole trace block, and on
     Cortex-M7 the DWT sits behind a software lock that CMSIS does not name
     consistently across versions, so it is written by address. Enabling this
     before SystemClock_Config is harmless: only differences are ever used, and
     those are all taken long after the clock has settled. If any of it fails
     the counter simply stays at zero -- scripts/dwt_report.py detects that
     case and refuses to report rather than printing 0.0 us per packet. */
  CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
  *(volatile uint32_t *)0xE0001FB0UL = 0xC5ACCE55UL; /* DWT_LAR unlock */
  DWT->CYCCNT = 0U;
  DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
#endif
  /* USER CODE END 1 */

  /* MPU Configuration--------------------------------------------------------*/
  MPU_Config();

  /* Enable the CPU Cache */

  /* Enable I-Cache---------------------------------------------------------*/
  SCB_EnableICache();

  /* Enable D-Cache---------------------------------------------------------*/
  SCB_EnableDCache();

  /* MCU Configuration--------------------------------------------------------*/

  /* Reset of all peripherals, Initializes the Flash interface and the Systick. */
  HAL_Init();

  /* USER CODE BEGIN Init */

  /* USER CODE END Init */

  /* Configure the system clock */
  SystemClock_Config();

  /* USER CODE BEGIN SysInit */

  /* USER CODE END SysInit */

  /* Initialize all configured peripherals */
  MX_GPIO_Init();
  MX_USB_OTG_FS_PCD_Init();
  MX_USART2_UART_Init();
  MX_TIM2_Init();
  /* USER CODE BEGIN 2 */
  HAL_TIM_Base_Start(&htim2);

  /* USER CODE END 2 */

  /* USER CODE BEGIN RTOS_MUTEX */
  /* add mutexes, ... */
  g_uart_mutex_id = osMutexCreate(osMutex(uartMutex));

  /* USER CODE END RTOS_MUTEX */

  /* USER CODE BEGIN RTOS_SEMAPHORES */
  /* add semaphores, ... */
  /* USER CODE END RTOS_SEMAPHORES */

  /* USER CODE BEGIN RTOS_TIMERS */
  /* start timers, add new ones, ... */
  /* USER CODE END RTOS_TIMERS */

  /* USER CODE BEGIN RTOS_QUEUES */
  /* add queues, ... */
  /* USER CODE END RTOS_QUEUES */

  /* Create the thread(s) */
  /* definition and creation of defaultTask */
  osThreadDef(defaultTask, StartDefaultTask, osPriorityNormal, 0, 512);
  defaultTaskHandle = osThreadCreate(osThread(defaultTask), NULL);

  /* USER CODE BEGIN RTOS_THREADS */
  /* add threads, ... */
#if BERPS_BENCH
  /* Bench build: time the schedule derivation with nothing else running,
     print, and halt. Lives inside a USER CODE block because the code
     generator drops anything placed outside one (2026-09-20). */
  berps_bench_run();
#endif
#if BERPS_HELLO == 1
  /* Hello world: clock tree and GPIO are up, nothing else. No RTOS, no lwIP,
     no MAC, no PHY access: the link is whatever the PHY's straps give it. */
  for (;;)
  {
    HAL_GPIO_TogglePin(LD2_GPIO_Port, LD2_Pin);
    HAL_Delay(250);
  }
#endif
#if BERPS_HELLO == 4
  /* Sleeping hello world: same clock tree and PLL as BERPS_HELLO=1, but the core
     waits in WFI and wakes only for the 1 kHz tick, so it draws far less while
     radiating the same clocks. Separates CURRENT from CLOCK as the cause of the
     216 MHz link failures (2026-09-20). */
  for (;;)
  {
    HAL_GPIO_TogglePin(LD2_GPIO_Port, LD2_Pin);
    uint32_t t_blink = HAL_GetTick();
    while ((HAL_GetTick() - t_blink) < 250U)
    {
      __WFI();
    }
  }
#endif

  /*
   * BERPS task:
   * Higher-priority worker task. It is woken by the TIM2 CH2 output-compare
   * interrupt at the configured slot start time.
   */
  osThreadDef(berpsTask, berps_task, osPriorityAboveNormal, 0, 512);
  berpsTaskHandle = osThreadCreate(osThread(berpsTask), NULL);

  /*
   * Clock-sync worker:
   * Low-priority blocking worker. epoch-plane task triggers it via udp_sync_request();
   * it runs the blocking timestamp exchange off the scheduler's critical path
   * and publishes the offset. Self-registers its handle on first run.
   */
  osThreadDef(syncTask, udp_sync_worker, osPriorityNormal, 0, 640);
  osThreadCreate(osThread(syncTask), NULL);

  /* The epoch plane: announces, sync admission, width estimate (berps_epoch_plane.c). */
  osThreadDef(epochPlaneTask, berps_epoch_plane_task, osPriorityNormal, 0, 512);
  osThreadCreate(osThread(epochPlaneTask), NULL);

  /* Cycle timing lives on TIM2 compare channels (CH2 wake, CH4 boundary
   * probe); berps_task arms them at runtime, nothing to start here. */

#if BERPS_STATUS_ENABLE
  osThreadDef(statusTask, berps_status_task, osPriorityNormal, 0, 512);
  berps_status_uart_rx_init(); /* UART side of the introspection endpoint */
  osThreadCreate(osThread(statusTask), NULL);
#endif

  /* :9000 printer, off the sender (2026-09-22). The sender printed its five
     status lines itself, at Normal, between its slots, and on a node whose
     slot fills the cycle there are 22 us between its last tick and the next
     slot start. The burst ran into that gap: on the ramps .101 started 49
     and 51 slots late per two hours, 5-8 ticks each, one per published sync
     result, every 9.2 s. */
  osThreadDef(logTask, berps_log_task, osPriorityNormal, 0, 512);
  osThreadCreate(osThread(logTask), NULL);

#if BERPS_USER_TASK
  /* Stand-in for user code, below everything else. It shares the idle priority
     with the FreeRTOS idle task, which yields at once while another task of its
     priority is ready (configIDLE_SHOULD_YIELD), so it gets all that is left. */
  osThreadDef(userTask, berps_user_task, osPriorityIdle, 0, 256);
  osThreadCreate(osThread(userTask), NULL);
#endif
  /* USER CODE END RTOS_THREADS */

  /* Start scheduler */
  osKernelStart();

  /* We should never get here as control is now taken by the scheduler */

  /* Infinite loop */
  /* USER CODE BEGIN WHILE */
  while (1)
  {
    HAL_GPIO_TogglePin(LD3_GPIO_Port, LD3_Pin);
    HAL_Delay(500);
    /* USER CODE END WHILE */

    /* USER CODE BEGIN 3 */
  }
  /* USER CODE END 3 */
}

/**
  * @brief System Clock Configuration
  * @retval None
  */
void SystemClock_Config(void)
{
  RCC_OscInitTypeDef RCC_OscInitStruct = {0};
  RCC_ClkInitTypeDef RCC_ClkInitStruct = {0};

  /** Configure LSE Drive Capability
  */
  HAL_PWR_EnableBkUpAccess();

  /** Configure the main internal regulator output voltage
  */
  __HAL_RCC_PWR_CLK_ENABLE();
  __HAL_PWR_VOLTAGESCALING_CONFIG(PWR_REGULATOR_VOLTAGE_SCALE1);

  /** Initializes the RCC Oscillators according to the specified parameters
  * in the RCC_OscInitTypeDef structure.
  */
  RCC_OscInitStruct.OscillatorType = RCC_OSCILLATORTYPE_HSE;
  RCC_OscInitStruct.HSEState = RCC_HSE_BYPASS;
  RCC_OscInitStruct.PLL.PLLState = RCC_PLL_ON;
  RCC_OscInitStruct.PLL.PLLSource = RCC_PLLSOURCE_HSE;
  RCC_OscInitStruct.PLL.PLLM = 4;
  RCC_OscInitStruct.PLL.PLLN = 216;
  RCC_OscInitStruct.PLL.PLLP = RCC_PLLP_DIV2;
  RCC_OscInitStruct.PLL.PLLQ = 9;
  RCC_OscInitStruct.PLL.PLLR = 2;
  if (HAL_RCC_OscConfig(&RCC_OscInitStruct) != HAL_OK)
  {
    Error_Handler();
  }

  /** Activate the Over-Drive mode
  */
  if (HAL_PWREx_EnableOverDrive() != HAL_OK)
  {
    Error_Handler();
  }

  /** Initializes the CPU, AHB and APB buses clocks
  */
  RCC_ClkInitStruct.ClockType = RCC_CLOCKTYPE_HCLK|RCC_CLOCKTYPE_SYSCLK
                              |RCC_CLOCKTYPE_PCLK1|RCC_CLOCKTYPE_PCLK2;
  RCC_ClkInitStruct.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
  RCC_ClkInitStruct.AHBCLKDivider = RCC_SYSCLK_DIV1;
  RCC_ClkInitStruct.APB1CLKDivider = RCC_HCLK_DIV4;
  RCC_ClkInitStruct.APB2CLKDivider = RCC_HCLK_DIV2;

  if (HAL_RCC_ClockConfig(&RCC_ClkInitStruct, FLASH_LATENCY_7) != HAL_OK)
  {
    Error_Handler();
  }
}

/**
  * @brief TIM2 Initialization Function
  * @param None
  * @retval None
  */
static void MX_TIM2_Init(void)
{

  /* USER CODE BEGIN TIM2_Init 0 */

  /* USER CODE END TIM2_Init 0 */

  TIM_ClockConfigTypeDef sClockSourceConfig = {0};
  TIM_MasterConfigTypeDef sMasterConfig = {0};
  TIM_OC_InitTypeDef sConfigOC = {0};

  /* USER CODE BEGIN TIM2_Init 1 */

  /* USER CODE END TIM2_Init 1 */
  htim2.Instance = TIM2;
  htim2.Init.Prescaler = 107;
  htim2.Init.CounterMode = TIM_COUNTERMODE_UP;
  htim2.Init.Period = 4294967295;
  htim2.Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
  htim2.Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_DISABLE;
  if (HAL_TIM_Base_Init(&htim2) != HAL_OK)
  {
    Error_Handler();
  }
  sClockSourceConfig.ClockSource = TIM_CLOCKSOURCE_INTERNAL;
  if (HAL_TIM_ConfigClockSource(&htim2, &sClockSourceConfig) != HAL_OK)
  {
    Error_Handler();
  }
  if (HAL_TIM_OC_Init(&htim2) != HAL_OK)
  {
    Error_Handler();
  }
  sMasterConfig.MasterOutputTrigger = TIM_TRGO_RESET;
  sMasterConfig.MasterSlaveMode = TIM_MASTERSLAVEMODE_DISABLE;
  if (HAL_TIMEx_MasterConfigSynchronization(&htim2, &sMasterConfig) != HAL_OK)
  {
    Error_Handler();
  }
  sConfigOC.OCMode = TIM_OCMODE_TIMING;
  sConfigOC.Pulse = 0;
  sConfigOC.OCPolarity = TIM_OCPOLARITY_HIGH;
  sConfigOC.OCFastMode = TIM_OCFAST_DISABLE;
  if (HAL_TIM_OC_ConfigChannel(&htim2, &sConfigOC, TIM_CHANNEL_1) != HAL_OK)
  {
    Error_Handler();
  }
  if (HAL_TIM_OC_ConfigChannel(&htim2, &sConfigOC, TIM_CHANNEL_2) != HAL_OK)
  {
    Error_Handler();
  }
  if (HAL_TIM_OC_ConfigChannel(&htim2, &sConfigOC, TIM_CHANNEL_3) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN TIM2_Init 2 */
  /* CH4: pre-slot lead wake (berps_wait_slot with lead_us > 0). Same TIMING mode as CH1-3;
     armed on demand via DIER, so no HAL_TIM_OC_Start is needed. */
  if (HAL_TIM_OC_ConfigChannel(&htim2, &sConfigOC, TIM_CHANNEL_4) != HAL_OK)
  {
    Error_Handler();
  }

  /* USER CODE END TIM2_Init 2 */

}

/**
  * @brief USART2 Initialization Function
  * @param None
  * @retval None
  */
static void MX_USART2_UART_Init(void)
{

  /* USER CODE BEGIN USART2_Init 0 */

  /* USER CODE END USART2_Init 0 */

  /* USER CODE BEGIN USART2_Init 1 */

  /* USER CODE END USART2_Init 1 */
  huart2.Instance = USART2;
  huart2.Init.BaudRate = 115200;
  huart2.Init.WordLength = UART_WORDLENGTH_8B;
  huart2.Init.StopBits = UART_STOPBITS_1;
  huart2.Init.Parity = UART_PARITY_NONE;
  huart2.Init.Mode = UART_MODE_TX_RX;
  huart2.Init.HwFlowCtl = UART_HWCONTROL_NONE;
  huart2.Init.OverSampling = UART_OVERSAMPLING_16;
  huart2.Init.OneBitSampling = UART_ONE_BIT_SAMPLE_DISABLE;
  huart2.AdvancedInit.AdvFeatureInit = UART_ADVFEATURE_NO_INIT;
  if (HAL_UART_Init(&huart2) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN USART2_Init 2 */

  /* USER CODE END USART2_Init 2 */

}

/**
  * @brief USB_OTG_FS Initialization Function
  * @param None
  * @retval None
  */
static void MX_USB_OTG_FS_PCD_Init(void)
{

  /* USER CODE BEGIN USB_OTG_FS_Init 0 */

  /* USER CODE END USB_OTG_FS_Init 0 */

  /* USER CODE BEGIN USB_OTG_FS_Init 1 */

  /* USER CODE END USB_OTG_FS_Init 1 */
  hpcd_USB_OTG_FS.Instance = USB_OTG_FS;
  hpcd_USB_OTG_FS.Init.dev_endpoints = 6;
  hpcd_USB_OTG_FS.Init.speed = PCD_SPEED_FULL;
  hpcd_USB_OTG_FS.Init.dma_enable = DISABLE;
  hpcd_USB_OTG_FS.Init.phy_itface = PCD_PHY_EMBEDDED;
  hpcd_USB_OTG_FS.Init.Sof_enable = ENABLE;
  hpcd_USB_OTG_FS.Init.low_power_enable = DISABLE;
  hpcd_USB_OTG_FS.Init.lpm_enable = DISABLE;
  hpcd_USB_OTG_FS.Init.vbus_sensing_enable = ENABLE;
  hpcd_USB_OTG_FS.Init.use_dedicated_ep1 = DISABLE;
  if (HAL_PCD_Init(&hpcd_USB_OTG_FS) != HAL_OK)
  {
    Error_Handler();
  }
  /* USER CODE BEGIN USB_OTG_FS_Init 2 */

  /* USER CODE END USB_OTG_FS_Init 2 */

}

/**
  * @brief GPIO Initialization Function
  * @param None
  * @retval None
  */
static void MX_GPIO_Init(void)
{
  GPIO_InitTypeDef GPIO_InitStruct = {0};
  /* USER CODE BEGIN MX_GPIO_Init_1 */

  /* USER CODE END MX_GPIO_Init_1 */

  /* GPIO Ports Clock Enable */
  __HAL_RCC_GPIOC_CLK_ENABLE();
  __HAL_RCC_GPIOH_CLK_ENABLE();
  __HAL_RCC_GPIOA_CLK_ENABLE();
  __HAL_RCC_GPIOB_CLK_ENABLE();
  __HAL_RCC_GPIOD_CLK_ENABLE();
  __HAL_RCC_GPIOG_CLK_ENABLE();

  /*Configure GPIO pin Output Level */
  HAL_GPIO_WritePin(GPIOB, LD1_Pin|LD3_Pin|LD2_Pin, GPIO_PIN_RESET);

  /*Configure GPIO pin Output Level */
  HAL_GPIO_WritePin(USB_PowerSwitchOn_GPIO_Port, USB_PowerSwitchOn_Pin, GPIO_PIN_RESET);

  /*Configure GPIO pin : USER_Btn_Pin */
  GPIO_InitStruct.Pin = USER_Btn_Pin;
  GPIO_InitStruct.Mode = GPIO_MODE_IT_RISING;
  GPIO_InitStruct.Pull = GPIO_NOPULL;
  HAL_GPIO_Init(USER_Btn_GPIO_Port, &GPIO_InitStruct);

  /*Configure GPIO pins : LD1_Pin LD3_Pin LD2_Pin */
  GPIO_InitStruct.Pin = LD1_Pin|LD3_Pin|LD2_Pin;
  GPIO_InitStruct.Mode = GPIO_MODE_OUTPUT_PP;
  GPIO_InitStruct.Pull = GPIO_NOPULL;
  GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_LOW;
  HAL_GPIO_Init(GPIOB, &GPIO_InitStruct);

  /*Configure GPIO pins : STLK_RX_Pin STLK_TX_Pin */
  GPIO_InitStruct.Pin = STLK_RX_Pin|STLK_TX_Pin;
  GPIO_InitStruct.Mode = GPIO_MODE_AF_PP;
  GPIO_InitStruct.Pull = GPIO_NOPULL;
  GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
  GPIO_InitStruct.Alternate = GPIO_AF7_USART3;
  HAL_GPIO_Init(GPIOD, &GPIO_InitStruct);

  /*Configure GPIO pin : USB_PowerSwitchOn_Pin */
  GPIO_InitStruct.Pin = USB_PowerSwitchOn_Pin;
  GPIO_InitStruct.Mode = GPIO_MODE_OUTPUT_PP;
  GPIO_InitStruct.Pull = GPIO_NOPULL;
  GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_LOW;
  HAL_GPIO_Init(USB_PowerSwitchOn_GPIO_Port, &GPIO_InitStruct);

  /*Configure GPIO pin : USB_OverCurrent_Pin */
  GPIO_InitStruct.Pin = USB_OverCurrent_Pin;
  GPIO_InitStruct.Mode = GPIO_MODE_INPUT;
  GPIO_InitStruct.Pull = GPIO_NOPULL;
  HAL_GPIO_Init(USB_OverCurrent_GPIO_Port, &GPIO_InitStruct);

  /* USER CODE BEGIN MX_GPIO_Init_2 */

  /* USER CODE END MX_GPIO_Init_2 */
}

/* USER CODE BEGIN 4 */
void berps_uart_write(const uint8_t *buf, int len)
{
  if (len <= 0)
  {
    return;
  }
  if (g_uart_mutex_id != NULL)
  {
    osMutexWait(g_uart_mutex_id, 50);
  }
  HAL_UART_Transmit(&huart2, (uint8_t *)buf, (uint16_t)len, 20);
  if (g_uart_mutex_id != NULL)
  {
    osMutexRelease(g_uart_mutex_id);
  }
}

/* Frames a slot planned but never put on the wire, by the exit that dropped
   them. None of these exits was counted before, which left the fleet's last
   0.012 % shortfall invisible (2026-09-19). Cumulative, printed on the
   :9000 line after b=; written only by the sender task, read by the :9000
   printer (single 32-bit words, never torn). */
static uint32_t g_shed_window = 0U; /* berps_can_send() closed the window */
static uint32_t g_shed_border = 0U; /* the next tick would cross the slot border */
static uint32_t g_shed_ring = 0U;   /* sendto failed: TX ring full */
static uint32_t g_late_slots = 0U;  /* slots whose first frame could not take tick 0 */
static uint32_t g_first_after_sync = 0U; /* slots that were the first after a new sync result */
static uint32_t g_late_after_sync = 0U;  /* ... and of those, the ones that started late */
static uint32_t g_late_us_max = 0U;      /* worst start past the grid origin, late slots only */
static uint32_t g_no_window = 0U;        /* lead wakes whose window never opened (no frame tried) */
/* Ticks of a granted slot that carried no frame although one was offered: the
   slot's width in ticks, capped at the offered count, minus the frames sent.
   Exact, on the board, whatever the exit (a late start, a shed border, a
   full ring); a slot missed outright is not in here, skp= counts it. */
static uint32_t g_unsent_ticks = 0U;

#if UDP_LOG
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "lwip/etharp.h" /* etharp_find_addr / etharp_request: the sink's ARP entry */
#include "lwip/tcpip.h"  /* LOCK_TCPIP_CORE around the ARP table */
#include "berps_protocol.h" /* berps_get_uid, BERPS_UID_LEN */

#define BERPS_LOG_PORT 9000

static int g_log_sock = -1;
static struct sockaddr_in g_log_addr;

static void berps_log_init(void)
{
  g_log_sock = socket(AF_INET, SOCK_DGRAM, 0);
  if (g_log_sock < 0)
  {
    berps_uart_write((const uint8_t *)"log: socket FAILED\r\n", 20);
    return;
  }
  berps_uart_write((const uint8_t *)"log: socket ok\r\n", 16);

  int on = 1;
  setsockopt(g_log_sock, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));

  memset(&g_log_addr, 0, sizeof(g_log_addr));
  g_log_addr.sin_family = AF_INET;
  g_log_addr.sin_port = htons(BERPS_LOG_PORT);
  g_log_addr.sin_addr.s_addr = inet_addr("10.100.1.255"); /* subnet broadcast */
}

static void berps_log(const char *s, int len)
{
  if (g_log_sock >= 0 && len > 0)
  {
    sendto(g_log_sock, s, len, 0,
           (struct sockaddr *)&g_log_addr, sizeof(g_log_addr));
  }
}
#define BERPS_LOAD_QUIET 0   /* announce only              -> tag Q  */
#define BERPS_LOAD_RAMP 1    /* triangular 1..RAMP_MAX     -> tag L  */
#define BERPS_LOAD_FIXED 2   /* uniform PCT% of fair share -> tag F90/F50 */
#define BERPS_LOAD_GRADED 3  /* static per-priority counts -> tag G  */
#define BERPS_LOAD_BREATHE 4 /* graded base + breathing cameras + greedy tail -> tag B */
#define BERPS_LOAD_SQUEEZE 5 /* FIXED fair share; priority 2 breathes up to the rest of the cycle -> tag S */

/* Multi-rate contracts. Off by default: with BERPS_MULTIRATE unset every node
   keeps period 1 and berps_schedule_is_due() returns true unconditionally,
   which is what every capture up to e189 measured.

   Set to 1 and each node announces a period from the table below. Peers learn
   it from the announce (berps_protocol.h), the majority vote treats a changed
   period as a changed contract, and berps_schedule_is_due() admits a node only
   on the cycles where (cycle % period) equals its UID hash phase. The member
   set of the schedule then varies from cycle to cycle, which nothing has
   exercised on hardware.

   Periods map the problem class onto the 33 ms cycle: cameras at 30 and 15 Hz,
   actuator status at 10 Hz, telemetry at 2 Hz, a thermal sensor at 1 Hz. */
#ifndef BERPS_MULTIRATE
#define BERPS_MULTIRATE 0
#endif
#if BERPS_MULTIRATE
/* Tail period override. The pri-6 entry doubles as BREATHE's greedy tail, and
   e217 runs that tail at camera rate: -DBERPS_PERIOD_TAIL=1 turns the 30 s
   thermal sensor into a greedy 30 Hz sender without touching the table. */
#ifndef BERPS_PERIOD_TAIL
#define BERPS_PERIOD_TAIL 30
#endif
static const uint16_t g_period_by_prio[11] = {1, 1, 2, 3, 3, 15, BERPS_PERIOD_TAIL, 3, 3, 15, 30};
#endif
#ifndef BERPS_LOAD_MODE

#define BERPS_LOAD_MODE BERPS_LOAD_RAMP
#endif

#ifndef BERPS_LOAD_PCT
#define BERPS_LOAD_PCT 90 /* FIXED mode only */
#endif

/* Fill the void. At FIXED-100 on the lattice the fleet leaves CYCLE_DUR -
   N * FAIR_PKTS ticks idle per cycle (4.18 ticks = 514 us at eleven nodes,
   t111). BERPS_TOPUP_N=k hands one packet above the fair share to the k
   highest priorities, so k = 4 fills the cycle to 268 of 268.18 ticks
   (t141-t144 step k = 1..4). Default 0 = the fair-share dataset. FIXED
   mode only; the announced width follows the demand, so admission sees
   25-tick contracts on the topped-up nodes and packs to the last tick. */
#ifndef BERPS_TOPUP_N
#define BERPS_TOPUP_N 0U
#endif

/* Staircase stagger: board pri N offers zero load for its first
   N * BERPS_STAGGER_S seconds (corrected clock, from its own first synced
   check), then its normal table value. 0 = off. Membership stays full the
   whole run (floor contracts), so each arrival is a contract CLIMB, not a
   membership join. Sweepable: BERPS_STAGGER_S=600 ./build.sh. */
#ifndef BERPS_STAGGER_S
#define BERPS_STAGGER_S 0U
#endif

#ifndef BERPS_FLEET_N
#define BERPS_FLEET_N 7U /* nodes sharing the cycle (fair-share divisor); -DBERPS_FLEET_N=11 for the full fleet */
#endif
/* Per-packet slot cost, and the load tables calibrated against it. The two build
   configurations are NOT interchangeable: at -O0 the send path costs 190 us of
   CPU and binds; at -Os it costs 98 us and the wire's 123 us binds (e137,
   93.9 Mbit/s in-slot = 98 % of the usable ceiling). Every table below is scaled
   by 190/123 between them so each holds the same *fraction of cycle capacity*
   rather than the same packet count -- otherwise GRADED would fall to 62 % fill
   at -Os and BREATHE would stop overloading at all, which is the one thing it
   exists to do.

   GCC defines __OPTIMIZE_SIZE__ for -Os only, so Debug and Release each get
   their own calibration from one source and a runner cannot silently build the
   wrong one. Verified on arm-none-eabi-gcc 14.3: -O0 defines neither macro,
   -Os defines __OPTIMIZE__ and __OPTIMIZE_SIZE__, -O2 only __OPTIMIZE__. */
#ifdef __OPTIMIZE_SIZE__
#define BERPS_PKT_WIRE_US 123U /* -Os: 1472 B payload in a 1538 B frame = 123 us \
                                  on 100 Mbit. The wire binds, not the stack. */
#else
#define BERPS_PKT_WIRE_US 190U /* -O0: measured e33; the send path is slower than \
                                  the wire and sets the floor itself. */
#endif
#define BERPS_DATA_US (BERPS_CYCLE_US - BERPS_FLEET_N * BERPS_GUARD_US)     /* airtime per cycle after the N guards */
#define BERPS_FAIR_PKTS (BERPS_DATA_US / BERPS_FLEET_N / BERPS_PKT_WIRE_US) /* fair 1/N slice @ N=7: 34 pkts at -Os, 22 at -O0 */
#if BERPS_TICK_CENTI_US > 0U
/* The frame's true wire time in centi-us, build-independent: 1538 B at
   100 Mbit = 123.04 us. BERPS_PKT_WIRE_US conflates loop and wire cost
   historically; the grid pitch must clear the physical wire time. */
#define BERPS_FRAME_WIRE_CENTI_US 12304U
_Static_assert(BERPS_TICK_CENTI_US > BERPS_FRAME_WIRE_CENTI_US,
               "grid pitch must exceed the frame's wire time");
/* TIM2 CH3 lead: the sender wakes this many microseconds before the
   scheduled slot, preps, then takes the window by polling -- no RTOS wait
   sits between the hardware slot start and tick 0. */
#define BERPS_GRID_PREP_LEAD_US BERPS_SENDER_LEAD_US /* knob: see berps_protocol.h */
#endif

/* tag carries the mode so a pre-flight query is unambiguous: Q / L / F90 / G / B */
#if BERPS_LOAD_MODE == BERPS_LOAD_QUIET
#define BERPS_PAYLOAD_TAG "Q"
#elif BERPS_LOAD_MODE == BERPS_LOAD_RAMP
#define BERPS_PAYLOAD_TAG "L"
#elif BERPS_LOAD_MODE == BERPS_LOAD_FIXED
#define BERPS_PAYLOAD_TAG "F" BERPS_STR(BERPS_LOAD_PCT)
#elif BERPS_LOAD_MODE == BERPS_LOAD_GRADED
#define BERPS_PAYLOAD_TAG "G"
#elif BERPS_LOAD_MODE == BERPS_LOAD_SQUEEZE
#define BERPS_PAYLOAD_TAG "S"
#else
#define BERPS_PAYLOAD_TAG "B"
#endif

/* Per-priority packet counts (index 0..6); GRADED and BREATHE each define their
   own table below, and unmapped (pri>6) falls to the last entry. A count above
   BERPS_FAIR_PKTS (34) oversubscribes that node's slot on purpose: on the
   shared-sink bench it drives the last-node-standing picture.

   Both tables were rescaled by 190/123 when BERPS_PKT_WIRE_US was corrected, so
   each holds the same *fraction of cycle capacity* as before rather than the
   same packet count -- otherwise GRADED would have fallen to 62 % fill and
   BREATHE would have stopped overloading at all, which is the one thing it
   exists to do. Pre-rescale values, for reproducing the -O0 dataset:
   GRADED {54,37,26,16,9,5,1}, BREATHE {52,40,33,4,2,1,45}, AMP 8. */

#if BERPS_LOAD_MODE == BERPS_LOAD_GRADED
/* Static mix: every node's count is steady, no breathing — the pure
   priority-ladder dataset. ~95 % fill in both calibrations. */
#ifdef __OPTIMIZE_SIZE__
static const uint8_t g_pkts_by_prio[11] = {83, 57, 40, 25, 14, 8, 2, 4, 3, 2, 1};
#else
static const uint8_t g_pkts_by_prio[11] = {54, 37, 26, 16, 9, 5, 1, 3, 2, 1, 1};
#endif
#endif
#if BERPS_LOAD_MODE == BERPS_LOAD_BREATHE
/* Greedy-tail mix: pri 6 offers well above fair share at the lowest priority,
   so it is the designated shed victim while pri 0..2 breathe. Calibrated for
   the tick lattice at guard 0, where the cycle holds 268 ticks and a node's
   fair share is 24 packets: the table sums to 268, the cameras swing it +/-36,
   so the fleet breathes from 232 ticks (87 %) to 304 (113 %). At the peak the
   cameras and pri 3..5 take 225 ticks and the tail's 67-tick ask does not fit,
   so it and every lower priority are cut, decay to a smaller ask, refit and
   ratchet back up; at the trough all eleven fit with room to spare.
   PRE-LATTICE VALUES (fair share 20 packets, guard 500 -- what t110-t159 and
   e244 measured): -Os {60,47,38,6,3,2,55,4,3,2,1}, -O0 {39,31,25,4,2,1,36,3,
   2,1,1}. Those peaked at 257 of 268 ticks once the lattice raised capacity,
   which is why every eleven-board breathe run after the lattice shows zero
   denials while the pre-lattice e244 sheds. */
#ifdef __OPTIMIZE_SIZE__
static const uint8_t g_pkts_by_prio[11] = {73, 57, 46, 7, 4, 2, 67, 5, 4, 2, 1};
#else
static const uint8_t g_pkts_by_prio[11] = {47, 38, 30, 5, 2, 1, 44, 4, 2, 1, 1};
#endif
/* Deterministic "camera bitrate" breathing on the top 3 priorities (pri 0..2):
   a triangle of ±BERPS_BREATHE_AMP packets over BERPS_BREATHE_PERIOD_US, phased
   on the shared corrected clock so every node computes the identical value.
   Trough at the minute boundary, peak at mid-minute -- the fleet inhales through
   the first half-minute and exhales through the second. At the peak, demand
   lifts just over the cycle, so the lowest priority sheds for the in-breath and
   recovers on the out-breath: graceful degradation on a repeatable schedule. */
#define BERPS_BREATHE_PERIOD_US 60000000ULL /* 60 s: inhale 0..30 s, exhale 30..60 s */
// #define BERPS_BREATHE_AMP       3           /* +/- packets on pri 0..2 at the extremes (5 at -Os) */
#ifdef __OPTIMIZE_SIZE__
#define BERPS_BREATHE_AMP 12
#else
#define BERPS_BREATHE_AMP 8
#endif

/**
 * @brief Signed packet offset for the current point in the breathing cycle.
 *
 * A symmetric triangle over BERPS_BREATHE_PERIOD_US derived from the shared
 * corrected clock: -AMP at the period boundary, rising to +AMP at the half
 * point (inhale), then falling back to -AMP (exhale). Identical on every node,
 * so the fleet breathes in lockstep with no per-board anchor.
 *
 * @return Packet delta in [-BERPS_BREATHE_AMP, +BERPS_BREATHE_AMP].
 */
static int32_t berps_breathe_delta(void)
{
  uint64_t phase = udp_sync_get_corrected_time_us() % BERPS_BREATHE_PERIOD_US;
  uint64_t half = BERPS_BREATHE_PERIOD_US / 2ULL;
  if (phase < half) /* inhale: -AMP -> +AMP */
  {
    return (int32_t)((2 * BERPS_BREATHE_AMP * phase) / half) - BERPS_BREATHE_AMP;
  }
  /* exhale: +AMP -> -AMP */
  return BERPS_BREATHE_AMP - (int32_t)((2 * BERPS_BREATHE_AMP * (phase - half)) / half);
}

#endif
#if BERPS_LOAD_MODE == BERPS_LOAD_SQUEEZE
/* Squeeze (camera test of 1 Dec 2026): every node offers its FIXED fair share,
   and priority 2 breathes in a trapezoid over BERPS_SQUEEZE_PERIOD_S, phased
   on the shared corrected clock: BERPS_SQUEEZE_HOLD_S at that share (from the
   period boundary), a flank up to BERPS_SQUEEZE_PEAK_PKTS, the same hold
   there, and a flank back down. The peak is what priorities 0 and 1 leave of
   the lattice cycle: 268 ticks less 2 x 25. At the top the three highest
   priorities fill the cycle exactly and the strict priority cut refuses
   everyone below; at the trough all eleven fit, as in FIXED 100. The peak
   must not exceed what fits: a node that asks for more is cut itself. */
#ifndef BERPS_SQUEEZE_PERIOD_S
#define BERPS_SQUEEZE_PERIOD_S 300ULL
#endif
#ifndef BERPS_SQUEEZE_HOLD_S
#define BERPS_SQUEEZE_HOLD_S 60ULL
#endif
_Static_assert(BERPS_SQUEEZE_PERIOD_S > 2ULL * BERPS_SQUEEZE_HOLD_S, "squeeze: the two holds must leave time for the flanks");
#ifndef BERPS_SQUEEZE_PEAK_PKTS
#define BERPS_SQUEEZE_PEAK_PKTS 218U
#endif
/* BERPS_SQUEEZE_CUT_CAM2 (take of 12-01 15:40): 1 = the breather is priority 1
   and the second camera priority 2 (berps_get_priority() swaps the two boards),
   and the breather's peak is the whole cycle less the FIRST camera's
   reservation: at the top the second camera loses its slot as well. */
#ifndef BERPS_SQUEEZE_CUT_CAM2
#define BERPS_SQUEEZE_CUT_CAM2 0
#endif
#if BERPS_SQUEEZE_CUT_CAM2
#define BERPS_SQUEEZE_PRIO 1U
#else
#define BERPS_SQUEEZE_PRIO 2U
#endif
/* Camera reservation (run t1092): 0 = priorities 0 and 1 keep the fair share,
   as in t1091. Otherwise the packets reserved for each of them; the other
   nine then share the rest of the cycle, the remainder of that division going
   one packet each to the highest of them, and the breather's peak is the
   whole rest. */
#ifndef BERPS_SQUEEZE_CAM_PKTS
#define BERPS_SQUEEZE_CAM_PKTS 0U
#endif
#ifndef BERPS_SQUEEZE_CAM2_PKTS
#define BERPS_SQUEEZE_CAM2_PKTS BERPS_SQUEEZE_CAM_PKTS /* priority 1, when it differs from priority 0 */
#endif
#define BERPS_SQUEEZE_CYCLE_PKTS 268U /* ticks of the lattice cycle at guard 0 */
_Static_assert(BERPS_SQUEEZE_CAM_PKTS + BERPS_SQUEEZE_CAM2_PKTS + 9U <= BERPS_SQUEEZE_CYCLE_PKTS, "squeeze: the camera reservation leaves no room for the other nine");
#endif
#define RAMP_MIN_PKTS 1U /* one packet: a minimal sensor sample, either build */
#ifdef __OPTIMIZE_SIZE__
#define RAMP_MAX_PKTS 278U /* ~116 % of a cycle at peak: forces the cap + last-node \
                              overstuff. 180 x 190/123, so the peak lands at the    \
                              same fraction of capacity as the -O0 table. */
#else
#define RAMP_MAX_PKTS 180U /* ~116 % of a cycle at peak, at 190 us per packet */
#endif
/* Triangle period for RAMP, in seconds; sweepable (BERPS_RAMP_PERIOD_S=3600
   ./build.sh) so the double-triangle repeatability run needs no source edit.
   7200 = the lineage default: one full up-down per 2 h stage. */
#ifndef BERPS_RAMP_PERIOD_S
#define BERPS_RAMP_PERIOD_S 7200ULL
#endif
#define RAMP_PERIOD (BERPS_RAMP_PERIOD_S * 1000000ULL)

#define BERPS_TEST_SINK_PORT 9001
#define BERPS_TEST_CHUNK 1472 /* one full MTU frame: 1500 - 20 IP - 8 UDP, no fragmentation */
#ifndef BERPS_SEED_CONTRACT
#define BERPS_SEED_CONTRACT 0
#endif

#if BERPS_STAGGER_S > 0U
/**
 * @brief Staircase gate: has this board's staggered start arrived?
 *
 * Latches its own first synced timestamp as t0, then holds the load at
 * zero until priority * BERPS_STAGGER_S seconds have passed. Boards
 * flash and sync together, so the steps land within seconds fleet-wide.
 *
 * @return true once this board's step has begun.
 */
static bool berps_stagger_started(void)
{
  static uint64_t t0 = 0;
  if (!udp_sync_is_synced())
  {
    return false;
  }
  uint64_t now = udp_sync_get_corrected_time_us();
  if (t0 == 0U)
  {
    t0 = now;
  }
  return (now - t0) >= (uint64_t)berps_get_priority() *
                           BERPS_STAGGER_S * 1000000ULL;
}
#endif

/**
 * @brief Packets to offer this slot, per the selected BERPS_LOAD_MODE.
 *
 * QUIET  -> 0 (announce only).
 * RAMP   -> triangular RAMP_MIN_PKTS..RAMP_MAX_PKTS over RAMP_PERIOD, phased on
 *           the shared corrected clock so the fleet ramps in lockstep.
 * FIXED  -> BERPS_LOAD_PCT% of BERPS_FAIR_PKTS, the packets one node fits in its
 *           fair 1/N slice; the same count on every node.
 * GRADED -> g_pkts_by_prio[priority], static camera-dominant mix; no breathing.
 * BREATHE -> greedy-tail mix; pri 0..2 breathe +/-BERPS_BREATHE_AMP over a minute
 *           (berps_breathe_delta), so peak load sheds the tail and the out-breath
 *           recovers it.

 *
 * FIXED/GRADED return a steady packet count each cycle. A node whose count fits
 * its slot drains and idles (the estimate settles); a node whose count exceeds
 * its slot fills every window, so the estimate ratchets toward the cap.
 * @return Packet count to attempt this slot; >= 1 except in QUIET.
 */
static uint32_t berps_nr_of_test_payload_packets(void)
{
#if BERPS_STAGGER_S > 0U
  if (!berps_stagger_started())
  {
    return 0U;
  }
#endif
#if BERPS_LOAD_MODE == BERPS_LOAD_QUIET
  return 0U;

#elif BERPS_LOAD_MODE == BERPS_LOAD_RAMP
  const uint64_t half_period = RAMP_PERIOD / 2ULL;
  const uint64_t range = (uint64_t)RAMP_MAX_PKTS - RAMP_MIN_PKTS;
  uint64_t phase = udp_sync_get_corrected_time_us() % RAMP_PERIOD;
  if (phase < half_period)
  {
    return RAMP_MIN_PKTS + (uint32_t)((range * phase) / half_period);
  }
  phase -= half_period;
  return RAMP_MAX_PKTS - (uint32_t)((range * phase) / half_period);

#elif BERPS_LOAD_MODE == BERPS_LOAD_FIXED
  uint32_t pkts = (BERPS_FAIR_PKTS * BERPS_LOAD_PCT) / 100U;
  if ((uint32_t)berps_get_priority() < BERPS_TOPUP_N)
  {
    pkts += 1U; /* the void, handed to the top BERPS_TOPUP_N priorities */
  }
  return (pkts < 1U) ? 1U : pkts;
#elif BERPS_LOAD_MODE == BERPS_LOAD_GRADED
  uint8_t pri = berps_get_priority();
  uint8_t pkts = (pri < 11U) ? g_pkts_by_prio[pri] : g_pkts_by_prio[10];
  return (pkts < 1U) ? 1U : (uint32_t)pkts;

#elif BERPS_LOAD_MODE == BERPS_LOAD_SQUEEZE
  uint32_t pkts;
  uint32_t peak = BERPS_SQUEEZE_PEAK_PKTS;
#if BERPS_SQUEEZE_CAM_PKTS > 0U
  {
    const uint32_t rest = BERPS_SQUEEZE_CYCLE_PKTS - BERPS_SQUEEZE_CAM_PKTS - BERPS_SQUEEZE_CAM2_PKTS;
    const uint32_t share = rest / 9U;
    const uint32_t extra = rest - 9U * share;
    const uint32_t pri = (uint32_t)berps_get_priority();
#if BERPS_SQUEEZE_CUT_CAM2
    if (pri == 0U)
    {
      pkts = BERPS_SQUEEZE_CAM_PKTS; /* the first camera's reservation */
    }
    else if (pri == 2U)
    {
      pkts = BERPS_SQUEEZE_CAM2_PKTS; /* the second camera, now below the breather */
    }
    else
    {
      /* the other nine in priority order: the breather (1) first, then 3..10 */
      const uint32_t idx = (pri == 1U) ? 0U : (pri - 2U);
      pkts = share + ((idx < extra) ? 1U : 0U);
    }
    peak = rest + BERPS_SQUEEZE_CAM2_PKTS; /* everything the FIRST camera leaves: the second camera is cut at the top */
#else
    if (pri < 2U)
    {
      pkts = (pri == 0U) ? BERPS_SQUEEZE_CAM_PKTS : BERPS_SQUEEZE_CAM2_PKTS; /* a camera's reservation */
    }
    else
    {
      pkts = share + (((pri - 2U) < extra) ? 1U : 0U);
    }
    peak = rest; /* the breather may take everything the cameras leave */
#endif
  }
#else
  pkts = (BERPS_FAIR_PKTS * BERPS_LOAD_PCT) / 100U;
  if ((uint32_t)berps_get_priority() < BERPS_TOPUP_N)
  {
    pkts += 1U; /* the void, as in FIXED */
  }
#endif
  if (pkts < 1U)
  {
    pkts = 1U;
  }
  if ((uint32_t)berps_get_priority() == BERPS_SQUEEZE_PRIO && peak > pkts)
  {
    const uint64_t period = BERPS_SQUEEZE_PERIOD_S * 1000000ULL;
    const uint64_t hold = BERPS_SQUEEZE_HOLD_S * 1000000ULL;   /* each plateau */
    const uint64_t flank = (period - 2ULL * hold) / 2ULL;      /* each slope */
    const uint64_t range = (uint64_t)peak - pkts;
    uint64_t phase = udp_sync_get_corrected_time_us() % period;
    uint64_t up; /* 0..flank: how far up the slope */
    if (phase < hold)
    {
      up = 0ULL; /* trough: all eleven fit */
    }
    else if (phase < hold + flank)
    {
      up = phase - hold; /* inhale */
    }
    else if (phase < 2ULL * hold + flank)
    {
      up = flank; /* peak: the three highest priorities fill the cycle */
    }
    else
    {
      up = period - phase; /* exhale */
    }
    pkts += (uint32_t)((range * up) / flank);
  }
  return pkts;

#else /* BERPS_LOAD_BREATHE */
  uint8_t pri = berps_get_priority();
  int32_t pkts = (pri < 11U) ? g_pkts_by_prio[pri] : g_pkts_by_prio[10];
  if (pri <= 2U) /* top 3 = cameras: variable bitrate via clock-phased breathing */
  {
    pkts += berps_breathe_delta();
  }
  return (pkts < 1) ? 1U : (uint32_t)pkts;
#endif
}
/* Sink socket and destination, opened once by berps_test_payload_init()
   before the sender's loop. Until 2026-09-22 these were function-local
   statics that the FIRST berps_test_payload_send() call set up lazily, i.e.
   inside the first slot, after the window had opened and before the slot's
   clock was read: with the bootstrap width of 2 ticks (247 us) the window
   had closed by then, so every rebooted node lost its first slot (churn:
   lmax 509-520 us on every rebooted node). */
static int g_tx_sock = -1;
static struct sockaddr_in g_tx_dst;

/* Payload ring in DMA-coherent memory (.dma_nc, see the linker script).
   lwIP's sendto zero-copies via netbuf_ref, so a buffer handed to it must
   stay untouched until the frame has drained the TX ring -- the stack never
   copies it, the DMA reads it in place.

   Depth is ETH_TX_DESC_CNT + 1: up to 16 frames can sit in the descriptor
   ring while a 17th buffer is being stamped, so at the moment slot i is
   rewritten the frames still in flight occupy the other 16 slots by
   construction. That makes reuse provably safe with no completion tracking.

   This was a single buffer, which is only safe while the send loop is
   slower than the wire. That held at -O0 (181 us/pkt against 123 us) and
   stopped holding at -Os (98 us), where it surfaced as 18.4 % phantom sink
   loss: one packet in four went out carrying its successor's sequence
   number. */
#define BERPS_TX_RING_N (ETH_TX_DESC_CNT + 1U)
static uint8_t g_tx_ring[BERPS_TX_RING_N][BERPS_TEST_CHUNK]
    __attribute__((section(".dma_nc"), aligned(32)));

/**
 * @brief Make sure the sink's MAC is in the ARP table; ask for it if it is not.
 *
 * ARP_QUEUEING is 0 (opt.h default, lwipopts.h leaves it), so while the
 * sink's address is being resolved lwIP queues ONE frame per entry and frees
 * the one queued before (etharp.c, etharp_query: "always queue one packet
 * per ARP request only"): seq 1 replaced seq 0, and seq 0 was lost after
 * its sendto() had succeeded -- churn: 16 of 22 reboots lost their first
 * data frame. Here the entry is resolved ahead of the frame: once after the
 * socket is up, and from the sender's loop whenever the slot wait returned
 * without a slot (every 1.2 s while the node has none), which also covers a
 * node regaining a slot after a long denial, since lwIP drops an entry
 * unused for ARP_MAXAGE (300 s). A stable entry costs a table lookup; only
 * a missing or pending one sends a request. The table belongs to the core,
 * hence the core lock (LWIP_TCPIP_CORE_LOCKING 1, the opt.h default). With
 * the link down nothing is sent: low_level_output would hold the core lock
 * for its 40 ms drain timeout.
 */
static bool berps_sink_arp_refresh(void)
{
  static uint32_t s_last_request = 0U;
  ip4_addr_t sink;
  struct eth_addr *mac = NULL;
  const ip4_addr_t *ip = NULL;
  bool known = false;
  if (g_tx_sock < 0)
  {
    return false;
  }
  ip4_addr_set_u32(&sink, g_tx_dst.sin_addr.s_addr);
  LOCK_TCPIP_CORE();
  if (netif_is_link_up(&gnetif)) /* read under the lock: the link thread flips it there */
  {
    uint32_t now = osKernelSysTick();
    known = (etharp_find_addr(&gnetif, &sink, &mac, &ip) >= 0);
    /* Missing: resolve it. Known: ask again every 120 s anyway. lwIP frees an
       entry unused for 300 s, and only an ARP frame from the sink's host resets
       its age; a node denied for longer than that would find no entry when it
       regains its slot, and a request creates none until the reply comes. */
    if (!known || ((now - s_last_request) > 120000U))
    {
      (void)etharp_request(&gnetif, &sink);
      s_last_request = now;
    }
  }
  UNLOCK_TCPIP_CORE();
  return known;
}

/**
 * @brief Open the sink socket and prepare the payload ring, once, before the first slot.
 *
 * Called from StartDefaultTask ahead of its loop, with the network up, so the
 * first slot finds the socket open and the ring stamped instead of paying for
 * both inside its window. Ends with an ARP refresh for the sink, so the first
 * frame does not have to resolve the sink's MAC either. A failed socket
 * leaves g_tx_sock at -1 and berps_test_payload_send() a no-op, as before.
 */
static void berps_test_payload_init(void)
{
  if (g_tx_sock >= 0)
  {
    return;
  }
  g_tx_sock = socket(AF_INET, SOCK_DGRAM, 0);
  if (g_tx_sock < 0)
  {
    return;
  }
  memset(&g_tx_dst, 0, sizeof(g_tx_dst));
  g_tx_dst.sin_family = AF_INET;
  g_tx_dst.sin_port = htons(BERPS_TEST_SINK_PORT);
  g_tx_dst.sin_addr.s_addr = inet_addr(BERPS_SERVER_IP);
  /* .dma_nc is NOLOAD, so startup does not zero it: the padding would
     otherwise be whatever survived the last reset, and it goes on the wire.
     Zero once here, then stamp the constant UID key into every slot so the
     per-packet path writes only the 12 bytes that actually change. */
  memset(g_tx_ring, 0, sizeof(g_tx_ring));
  uint32_t k = berps_uid_key();
  for (uint32_t i = 0; i < BERPS_TX_RING_N; i++)
  {
    memcpy(g_tx_ring[i], &k, 4);
  }
  (void)berps_sink_arp_refresh(); /* usually too early: the link comes up later, the
                                     sender's wait loop resolves the sink every 100 ms */
}

/**
 * @brief Emit this data slot's synthetic load to the PC sink (UDP :9001).
 *
 * Sends up to berps_nr_of_test_payload_packets() datagrams of BERPS_TEST_CHUNK bytes
 * to BERPS_SERVER_IP:BERPS_TEST_SINK_PORT, stopping early when the slot window
 * runs out (shed load) or the TX ring backs up (sendto error: the port is the
 * bottleneck, so back off). Each datagram carries [uid_key u32 LE][seq u32 LE]
 * [pad] so berps_sink.py attributes throughput and detects loss per board. A
 * no-op when the count is 0, so one firmware serves both capture arms.
 *
 * @return Number of datagrams actually sent this slot.
 */
static int berps_test_payload_send(void)
{
  static uint32_t seq = 0;
  static uint32_t ring_i = 0;
#if BERPS_CAMERA
  /* Stand-in for the second (720p30) camera stream, NOT that stream: sends
     each JPEG chunk BERPS_CAM_DUP_SEND times (the camera module stamps a
     chunk once; this resends the identical bytes under fresh seq numbers)
     to roughly double the packet rate while only one real sensor stream
     exists. The content stays 1080p/15 fps -- no new frames are produced --
     so this does not meet the two-stream goal; it is a load stand-in only.
     cam_sink.py drops the repeat by its unchanged chunk index. Set to 1 to
     disable. */
#ifndef BERPS_CAM_DUP_SEND
#define BERPS_CAM_DUP_SEND 1U
#endif
  static uint32_t cam_dup_sent = 0U; /* sends done of the chunk currently peeked */
#endif

  if (g_tx_sock < 0)
  {
    return 0; /* berps_test_payload_init() could not open the socket */
  }
  int remaining = (int)berps_nr_of_test_payload_packets();
#if BERPS_CAMERA
  /* Camera node: the JPEG chunk ring replaces the synthetic payload. The
     table value above stays the demand the node announces; the slot carries
     what the sensor has ready, at most that many frames, and idles when the
     ring is empty. Bytes 0-27 of every datagram keep the sink's layout (key,
     seq, send stamp, schedule digest); the schedule blob is not carried
     (count 0 at byte 28), the camera chunk header and the JPEG follow. */
  static bool cam_seen = false; /* once a camera node, always: a dead stream idles */
  const bool cam = berps_camera_stream_active();
  cam_seen = cam_seen || cam;
  /* Top-up (12-01): 1 = when the chunks counted at the slot start have gone
     out and the slot's table value is not used up, the chunks that became
     ready while the slot was sending go out in the same slot. A frame fills
     the ring evenly over about 57 ms; without this the ring had to hold a
     whole cycle of it (t1091: overflow at 230 KB per frame, 89 usable
     chunks). 0 = one count at the slot start, as before. */
#ifndef BERPS_CAM_TOPUP
#define BERPS_CAM_TOPUP 1
#endif
#if BERPS_CAM_TOPUP
  const uint32_t cam_table = (uint32_t)remaining; /* what the slot may carry: the table value */
#endif
  if (cam)
  {
    uint32_t ready = berps_camera_chunks_ready();
    /* sends still owed: every ready chunk, less the copies of the first one
       already out in an earlier slot (a failed second copy leaves it peeked) */
    uint32_t budget = ready * BERPS_CAM_DUP_SEND - ((ready > 0U) ? cam_dup_sent : 0U);
    berps_camera_set_budget((uint32_t)remaining, BERPS_CAM_DUP_SEND); /* the table value: the quality controller's cap */
    if ((uint32_t)remaining > budget)
    {
      remaining = (int)budget;
    }
  }
  else if (cam_seen)
  {
    remaining = 0; /* the stream stopped: no synthetic load in its place */
  }
#endif
  int sent = 0;
  uint64_t sd_cycle;
  uint32_t sd_hash;
  static uint8_t sd_blob[BERPS_SCHED_BLOB_MAX]; /* sender task is sole caller */
  uint16_t sd_blob_len;
  berps_get_schedule_digest(&sd_cycle, &sd_hash, sd_blob, &sd_blob_len);
#if BERPS_TICK_CENTI_US > 0U
  /* Tick pacing, absolute, centi-us pitch via Bresenham edges: packet k
     leaves at grid origin + (k * pitch + 50) / 100. A late wake-up skips
     the missed ticks instead of shifting the train, so the final frame
     always finishes inside the slot. The spin runs on the raw TIM2
     microsecond clock and waits at most one tick per packet. */
  uint32_t grid0 = berps_slot_start_lo32();
  uint32_t gwidth_centi =
      BERPS_DUR_TO_CENTI_US(berps_slot_open_width_dur()); /* the width this window was opened with */
  uint32_t tick_k = ((udp_sync_get_raw_time_lo32() - grid0) * 100U) /
                    BERPS_TICK_CENTI_US; /* floor: arriving a few microseconds
                    into tick 0 claims it slightly late instead of shedding it */
  /* Ticks this slot was granted that a frame was offered for: the width is a
     whole number of ticks (BERPS_DUR_TO_CENTI_US of a tick count), capped at
     the offered count so a node that drains and idles is not short. Against
     `sent` at the exit this is the slot's shortfall, whatever caused it. */
  uint32_t avail = gwidth_centi / BERPS_TICK_CENTI_US;
  if (avail > (uint32_t)remaining)
  {
    avail = (uint32_t)remaining;
  }
  {
    static uint32_t s_sync_seen = 0U;
    uint32_t sync_now = udp_sync_result_seq();
    bool first_after_sync = (sync_now != s_sync_seen);
    s_sync_seen = sync_now;
    if (first_after_sync)
    {
      g_first_after_sync++;
    }
    if (tick_k > 0U)
    {
      uint32_t late_us = udp_sync_get_raw_time_lo32() - grid0;
      g_late_slots++;
      if (first_after_sync)
      {
        g_late_after_sync++;
      }
      if (late_us > g_late_us_max)
      {
        g_late_us_max = late_us;
      }
    }
  }
#if !BERPS_SEND_TIMER_PACED
  /* Tick 0 decided: step down to AboveNormal for the rest of the slot. Still
     above the Normal tasks, whose time slices pushed late-slot frames past the
     deadline (t425: 132 per 20 min, window closed); level with the BERPS task,
     so it keeps its tick -- t426 held High through the slot and lost whole
     slots. The loop top restores Normal. */
  osThreadSetPriority(osThreadGetId(), osPriorityAboveNormal);
#endif /* timer-paced: the sender sleeps between frames and stays at High */
#endif
  while (remaining > 0)
  {
    uint32_t left_us = 0;
    if (!berps_can_send(&left_us))
    {
      g_shed_window += (uint32_t)remaining;
      break; /* window exhausted: the rest is this cycle's shed load */
    }
#if BERPS_CAMERA && (BERPS_CAM_DUP_SEND > 1U)
    /* Duplicate send: the buffer and the chunk are taken here, ahead of the
       tick wait, so that the copy of a repeat (about 12 us) does not sit
       between the tick and the send. Single-send builds keep the order they
       were measured with (below). */
    uint8_t *buf = g_tx_ring[ring_i];
    bool cam_repeat = false;
    if (cam)
    {
      uint8_t *chunk = berps_camera_chunk_peek(); /* the oldest ready chunk, key stamped */
      if (chunk == NULL)
      {
        break; /* cannot happen: only this task releases chunks; defensive */
      }
      if (cam_dup_sent > 0U)
      {
        /* A repeat goes out from the payload ring, under its own sequence
           number and send stamp: the first copy may still sit in the ETH TX
           ring with the chunk's own buffer, which must not be re-stamped
           under it (bug hunt of 10-04). The payload ring's depth protects
           the repeat as it protects every synthetic frame. */
        memcpy(buf, chunk, BERPS_TEST_CHUNK);
        cam_repeat = true;
      }
      else
      {
        buf = chunk;
      }
    }
#endif
#if BERPS_TICK_CENTI_US > 0U
    if (((tick_k + 1U) * BERPS_TICK_CENTI_US) > gwidth_centi)
    {
      g_shed_border += (uint32_t)remaining;
      break; /* the next tick's frame would cross the border: shed, and priced */
    }
    {
      uint32_t target = grid0 + (tick_k * BERPS_TICK_CENTI_US + 50U) / 100U;
#if BERPS_SEND_TIMER_PACED
      /* Sleep until the tick: TIM2 CH3 wakes us. A tick already reached (tick 0,
         or a frame that ran long) returns at once. */
      berps_sender_tick_wait(target);
#else
      while ((int32_t)(target - udp_sync_get_raw_time_lo32()) > 0)
      {
      }
#endif
    }
    tick_k++;
#endif
#if !(BERPS_CAMERA && (BERPS_CAM_DUP_SEND > 1U))
    uint8_t *buf = g_tx_ring[ring_i];
#if BERPS_CAMERA
    bool cam_repeat = false;
    if (cam)
    {
      uint8_t *chunk = berps_camera_chunk_peek(); /* the oldest ready chunk, key stamped */
      if (chunk == NULL)
      {
        break; /* cannot happen: only this task releases chunks; defensive */
      }
      if (cam_dup_sent > 0U)
      {
        /* A repeat goes out from the payload ring, under its own sequence
           number and send stamp: the first copy may still sit in the ETH TX
           ring with the chunk's own buffer, which must not be re-stamped
           under it (bug hunt of 10-04). The payload ring's depth protects
           the repeat as it protects every synthetic frame. */
        memcpy(buf, chunk, BERPS_TEST_CHUNK);
        cam_repeat = true;
      }
      else
      {
        buf = chunk;
      }
    }
#endif
#endif
    memcpy(buf + 4, &seq, 4);
    memcpy(buf + 16, &sd_cycle, 8); /* schedule digest: cycle ... */
    memcpy(buf + 24, &sd_hash, 4);  /* ... and hash, constant across the slot */
#if BERPS_CAMERA
    if (!cam)
#endif
    {
      memcpy(buf + 28, sd_blob, sd_blob_len); /* the schedule itself: count, then
                                                 uid_key/offset/est per candidate
                                                 -- diffable at the sink */
    }
    /* Corrected-time send stamp: the fleet is disciplined to the same server
       the sink runs on, so the receiver can subtract this from its own clock
       and read one-way latency directly. Written per packet, immediately
       before the handoff, so it measures the stack and the wire, not the
       slot's start. */
    uint64_t tx_us = udp_sync_get_corrected_time_us();
    memcpy(buf + 8, &tx_us, 8);
#if BERPS_DWT_PROBE
    /* Gate open only across our own send, so the driver leg cannot pick up a
       sync exchange or an ARP that another thread pushes out meanwhile. */
    uint32_t t_send = BERPS_DWT_NOW();
    g_dwt_gate = 1U;
#endif
    int rc = sendto(g_tx_sock, buf, BERPS_TEST_CHUNK, 0,
                    (struct sockaddr *)&g_tx_dst, sizeof(g_tx_dst));
#if BERPS_DWT_PROBE
    g_dwt_gate = 0U;
    if (rc >= 0)
    {
      /* Failed sends are excluded: a rejected call never reached the driver,
         so counting it would credit the stack leg with work never done. */
      g_dwt_tot_cy += (uint64_t)(BERPS_DWT_NOW() - t_send);
      g_dwt_pkts++;
    }
#endif
    if (rc < 0)
    {
      g_shed_ring += (uint32_t)remaining;
      break; /* TX ring full: back off, the 100 Mbit port is the bottleneck */
    }
    /* Both advance only on success. A locally refused send never reached the
       wire, so burning its sequence number would show at the sink as loss that
       never happened -- which is what made the 18.4 % figure so hard to read.
       Sink loss is now a pure wire-loss measure. */
    seq++;
#if BERPS_CAMERA
    if (cam)
    {
      if (cam_repeat)
      {
        ring_i = (ring_i + 1U) % BERPS_TX_RING_N; /* the repeat used a payload-ring slot */
      }
      /* Same chunk, peeked again next iteration, until it has gone out
         BERPS_CAM_DUP_SEND times; then it is released like any other. */
      if (++cam_dup_sent >= BERPS_CAM_DUP_SEND)
      {
        berps_camera_chunk_release(); /* the ring keeps the slot until the frame left the ETH ring */
        cam_dup_sent = 0U;
      }
    }
    else
#endif
    {
      ring_i = (ring_i + 1U) % BERPS_TX_RING_N;
    }
    sent++;
    remaining--;
#if BERPS_CAMERA && BERPS_CAM_TOPUP
    if (cam && remaining == 0 && (uint32_t)sent < cam_table)
    {
      /* the chunks that became ready during this slot, as far as the table value reaches */
      uint32_t ready_now = berps_camera_chunks_ready();
      uint32_t owed = ready_now * BERPS_CAM_DUP_SEND - ((ready_now > 0U) ? cam_dup_sent : 0U);
      uint32_t room = cam_table - (uint32_t)sent;
      remaining = (int)((owed < room) ? owed : room);
#if BERPS_TICK_CENTI_US > 0U
      /* they are offered now: the shortfall count at the exit includes them */
      avail = gwidth_centi / BERPS_TICK_CENTI_US;
      if (avail > (uint32_t)(sent + remaining))
      {
        avail = (uint32_t)(sent + remaining);
      }
#endif
    }
#endif
  }
#if BERPS_TICK_CENTI_US > 0U
  if (avail > (uint32_t)sent)
  {
    g_unsent_ticks += avail - (uint32_t)sent; /* uns= on the :9000 line */
  }
#endif
  return sent;
}

#endif

/* How close the own slot may come before a :9000 line is held back: the
   longest line (pass, 263 us of CPU, t475 footprints) plus its wake-up
   (~14 us), plus a cycle job that preempts it (up to 131 us, the fleet's
   pas_max), plus a peer announce read (54 us) and a clock step applied by
   that job (up to 90 us, t457): 552 us at worst, rounded up. With
   BERPS_SYNC_APPLY_AT_PASS=1 a step lands only inside the cycle pass, never
   between the arming of the slot-start compare and the slot, so that sum is
   the whole exposure: a line checked just before the pass, for a slot in the
   first ~600 us of the next cycle (.101 at +18 us in t475). Even then the
   cost is a wait of a few tens of us on tick 0 for the core lock, not a lost
   tick. Review of 22 Sep: raised from 500 to 600. */
static const uint32_t k_log_slot_lead_us = 600U;

/**
 * @brief Before each :9000 line: start it on a fresh kernel tick, and not inside the own slot.
 *
 * One line per tick. The five lines went out back to back, 978 us of CPU in
 * one piece (status 147, wake 243, pass 263, user 134, rxs 191 us; t475
 * footprints), 22 us under the 1 ms edge of gap_h: whatever else ran inside
 * it pushed it over (t475: 942 of 8,600 intervals at 1-2 ms; a peer announce
 * read after it, +54 us, in two thirds of them, the cycle job, +114 us, in
 * one in eight). Blocked for a tick between lines, the idle-level user task
 * runs in between, and its longest lock-out from this task is one line (the
 * pass line) instead of the set. The lines keep their order and content;
 * they leave 1 ms apart instead of within 1 ms.
 *
 * Off the own slot. A line inside it gets only what the sender leaves of each
 * tick (it takes about 63 us of every 123 us), so it lasts about twice its
 * CPU time, and its frame sits between the slot's data frames and pushes the
 * later ones back by 20-28 us. t475: the 37 lock-outs of 1.3-2.2 ms were all
 * the burst inside the own slot (1,727 us span for 831 us of log work;
 * longest 2,195 us), reached by syncs that were not held behind the slot.
 * The slot is found the way the sync hold finds it
 * (berps_sync_wait_past_own_slot): cycle start on the corrected grid plus
 * this node's offset, as wide as the contract in effect. Until the cycle
 * pass, berps_get_slot_start_us() still names the current cycle's offset: a
 * slot that moves to a different offset within ~600 us after the next
 * boundary (a membership change, a multirate node due next cycle) is not seen
 * by a check made before that pass. The sync hold has the same blind spot; it
 * costs at most one line inside such a slot, and is accepted. If it is open or
 * opens within k_log_slot_lead_us, the line sleeps past its end. Every cycle
 * is taken to carry a slot; on a node that is not due the line waits at most
 * one slot for nothing. One wait per line, so a line is never held longer
 * than the lead, the slot and two kernel ticks. A node without a slot yet,
 * or one whose slot leaves less than two kernel ticks plus the lead of the
 * cycle free (the ramps' full-cycle node: 22 us), prints at once: there is
 * no free stretch to move the line to.
 *
 * @param first true for the set's first line, which the 20 ms poll has just woken on a tick.
 */
static void berps_log_line_start(bool first)
{
  if (!first)
  {
    osDelay(1); /* the rest of this tick goes to the user task */
  }
  uint32_t width = BERPS_DUR_TO_US(berps_epoch_plane_get_duration_in_effect());
  if ((width == 0U) || ((width + 2000U + k_log_slot_lead_us) > BERPS_CYCLE_US))
  {
    return;
  }
  uint64_t now = udp_sync_get_corrected_time_us();
  uint64_t start =
      (now / (uint64_t)BERPS_CYCLE_US) * (uint64_t)BERPS_CYCLE_US +
      (uint64_t)berps_get_slot_start_us();
  uint64_t release = start + (uint64_t)width;

  if (release <= now)
  {
    /* this cycle's slot is already behind us: look at the next one */
    start += BERPS_CYCLE_US;
    release += BERPS_CYCLE_US;
  }
  if (start > now + (uint64_t)k_log_slot_lead_us)
  {
    return; /* the line is out before the slot opens */
  }
  /* +2 ticks: one for the floor, one for the part of the current tick that
     has gone already, so the wake lies past the release (by at most 2 ms) */
  osDelay((uint32_t)((release - now) / 1000U) + 2U);
}

/**
 * @brief The :9000 printer: the status line and the probe lines, one set per published sync result.
 *
 * Its own task since 2026-09-22. The sender printed these lines itself, at
 * Normal, between its slots: five berps_log() calls, each a UDP send through
 * the stack, and on a node whose slot fills the cycle there are 22 us between
 * its last tick and the next slot start. The burst ran into that gap: on the
 * ramps .101 started 49 and 51 slots late per two hours, 5-8 ticks each, one
 * per published sync result, every 9.2 s. Here the lines run at Normal while
 * the sender sits at High in its slot wait, so a slot start preempts them.
 * Polls the sync result sequence every 20 ms, then prints one line per kernel
 * tick, none of them inside the own slot (berps_log_line_start). Everything
 * it prints is a single 32-bit word written by one task and read whole here,
 * or an accessor; gmax is the one value it clears (see berps_user_task).
 *
 * @param argument unused.
 */
static void berps_log_task(void const *argument)
{
  (void)argument;
  uint32_t key = berps_uid_key();
  uint32_t last_sync_seq = 0;
  uint32_t log_cnt = 0;
  static char b[384]; /* the :9000 status line is 240 chars and grows with its counters */

  for (;;)
  {
    osDelay(20);
    uint32_t seq = udp_sync_result_seq();
    if (seq != last_sync_seq)
    {
      last_sync_seq = seq;
      berps_log_line_start(true);
      char ipbuf[16];
      ip4addr_ntoa_r(netif_ip4_addr(&gnetif), ipbuf, sizeof(ipbuf));
      /* :9000 status line, one per published sync result. Fields:
      ip/k     board address / FNV-1a UID key
      cnt      status lines since boot
      sync  successful bursts since boot
      hookmiss replies the ISR hook failed to stamp (fallback t4)
      off      raw->corrected clock offset us (absolute, large is normal)
      rtt      best RTT of the burst
      margin  worst-best RTT within it
      rtt5     best RTT of first 5
      doff    offset(min8)-offset(min5)
      sdur     last clean burst duration us (capped at CYCLE/2)
      dslot    announced data-slot width us (max history + buffer)
      n        exchanges got/attempted
      esl      slots with an open window but nothing sent
      lts      slots lost to an overlapping sync exchange
      stale    announces rejected: sender epoch behind the arrival epoch
      fut      announces rejected: sender epoch ahead of the arrival epoch
      qdrop    announces the arrival FIFO refused (full/oversize); 0 expected
      b       build tag
      shw/shb/shr frames planned but not sent: window closed / tick border /
               TX ring full (after b=, so existing parsers ignore them)
      late     slots whose first frame could not take tick 0
      fsy/lsy  slots first after a new sync result / of those, late
      lmax     worst start past the grid origin in us, late slots only
      nowin    lead wakes whose window never opened (a whole slot not tried)
      lign     lead wakes ignored as not current (a whole slot not prepared)
      sovl     slots sent although a sync burst was in flight (BERPS_SYNC_TAKES_SLOT 0)
      uns      ticks of a granted slot that carried no frame although one was offered
      skp      slots whose window had closed again before the sender arrived
      zw       builds that listed this node with a contract of width zero: nothing
               to send, no slot armed (the counterpart of esl) */

      int n = snprintf(b, sizeof(b),
                       "ip=%s k=%08lX cnt=%lu sync=%lu hookmiss=%lu off=%ld rtt=%ld margin=%ld rtt5=%ld doff=%ld sdur=%lu dslot=%lu n=%d/%d esl=%lu lts=%lu stale=%lu fut=%lu qdrop=%lu b=%s%s shw=%lu shb=%lu shr=%lu late=%lu fsy=%lu lsy=%lu lmax=%lu nowin=%lu lign=%lu sovl=%lu uns=%lu skp=%lu zw=%lu \r\n",
                       ipbuf,
                       (unsigned long)key,
                       (unsigned long)(++log_cnt),
                       (unsigned long)udp_sync_get_sync_count(),
                       (unsigned long)udp_sync_hook_miss_count(),
                       (long)udp_sync_get_published_offset_us(),
                       (long)udp_sync_last_rtt_us(),
                       (long)udp_sync_last_rtt_margin_us(),
                       (long)udp_sync_last_rtt5_us(),
                       (long)udp_sync_last_doff_us(),
                       (unsigned long)udp_sync_get_estimated_clock_sync_duration_us(),
                       (unsigned long)berps_epoch_plane_get_duration_in_effect(),
                       udp_sync_last_n(),
                       SYNC_ROUNDTRIPS,
                       (unsigned long)berps_slots_empty(),
                       (unsigned long)berps_slots_lost_to_sync(),
                       (unsigned long)berps_membership_stale_count(),
                       (unsigned long)berps_membership_future_count(),
                       (unsigned long)berps_announce_fifo_drop_count(),
                       BERPS_BUILD_TAG,
                       BERPS_PAYLOAD_TAG,
                       (unsigned long)g_shed_window,
                       (unsigned long)g_shed_border,
                       (unsigned long)g_shed_ring,
                       (unsigned long)g_late_slots,
                       (unsigned long)g_first_after_sync,
                       (unsigned long)g_late_after_sync,
                       (unsigned long)g_late_us_max,
                       (unsigned long)g_no_window,
                       (unsigned long)berps_lead_ignored_count(),
                       (unsigned long)berps_slots_over_sync(),
                       (unsigned long)g_unsent_ticks,
                       (unsigned long)berps_slots_missed_closed(),
                       (unsigned long)berps_get_zero_width_count());
      if (n >= (int)sizeof(b))
      {
        n = (int)sizeof(b) - 1; /* snprintf reports the untruncated length */
      }
#if UDP_LOG
      berps_log(b, n);
#if BERPS_WAKE_PROBE
      {
        static char wb[520]; /* the pass line is the longer of the two */
        static char pb[520]; /* the pass line's own: berps_log sends without copying
                                (lwip_sendto -> netbuf_ref), so the wake frame can still
                                sit in the TX ring while the next line is formatted. On a
                                node whose slot fills the cycle it does: t477 sent five
                                wake lines with their first 19 bytes overwritten by the
                                pass line ("wake mode=1 isr_n=1" -> "pass lead=500 jovr="). */
        berps_log_line_start(false);
        int wn = snprintf(wb, sizeof(wb), "ip=%s k=%08lX wake mode=%d", ipbuf,
                          (unsigned long)key, (int)BERPS_WAKE_PROBE);
        wn += berps_wake_probe_format(wb + wn, (int)sizeof(wb) - wn);
        wn += snprintf(wb + wn, sizeof(wb) - (size_t)wn, " b=%s%s\r\n", BERPS_BUILD_TAG, BERPS_PAYLOAD_TAG);
        berps_log(wb, wn);
        /* the cycle task's pass: how long it takes, for the lead of restructure step 6 */
        berps_log_line_start(false);
        wn = snprintf(pb, sizeof(pb), "ip=%s k=%08lX pass", ipbuf, (unsigned long)key);
        wn += berps_pass_probe_format(pb + wn, (int)sizeof(pb) - wn);
        wn += snprintf(pb + wn, sizeof(pb) - (size_t)wn, " b=%s%s\r\n", BERPS_BUILD_TAG, BERPS_PAYLOAD_TAG);
        berps_log(pb, wn);
      }
#endif
#if BERPS_USER_TASK
      /* What the stand-in for user code got: cumulative, like the DWT line
         below, so a lost log packet costs nothing. heap/hmin: FreeRTOS heap
         free now / at its lowest, because this build adds a task to it. */
      {
        static char ub[300];
        berps_log_line_start(false); /* before the read: gmax then holds the lines above */
        uint32_t gmax = g_user_gap_max_us;
        g_user_gap_max_us = 0U;
        int un = snprintf(ub, sizeof(ub),
                          "ip=%s k=%08lX user run_us=%lu gap_us=%lu gaps=%lu gmax=%lu heap=%lu hmin=%lu irq=%lu/%lu/%lu gap_h=",
                          ipbuf,
                          (unsigned long)key,
                          (unsigned long)g_user_run_us,
                          (unsigned long)g_user_gap_us,
                          (unsigned long)g_user_gaps,
                          (unsigned long)gmax,
                          (unsigned long)xPortGetFreeHeapSize(),
                          (unsigned long)xPortGetMinimumEverFreeHeapSize(),
                          /* irq: NVIC levels of TIM2/ETH/USART2 as the core has them,
                             read back so the recording proves BERPS_IRQ_PRIO_IO */
                          (unsigned long)NVIC_GetPriority(TIM2_IRQn),
                          (unsigned long)NVIC_GetPriority(ETH_IRQn),
                          (unsigned long)NVIC_GetPriority(USART2_IRQn));
        for (uint32_t i = 0U; i < BERPS_USER_GAP_BINS; i++)
        {
          un += snprintf(ub + un, sizeof(ub) - (size_t)un, "%s%lu", (i == 0U) ? "" : "/",
                         (unsigned long)g_user_gap_bin[i]);
        }
        un += snprintf(ub + un, sizeof(ub) - (size_t)un, " b=%s%s\r\n", BERPS_BUILD_TAG, BERPS_PAYLOAD_TAG);
        berps_log(ub, un);
      }
#endif
#if BERPS_RX_ISR_STAMP
      /* Arrival stamps taken in the ETH interrupt: how many frames carried one,
         and how old it was when the EthIf thread read the frame. Cumulative. */
      {
        static char rb[420];
        berps_log_line_start(false);
        int rn = snprintf(rb, sizeof(rb), "ip=%s k=%08lX rxs", ipbuf, (unsigned long)key);
        rn += udp_sync_rx_stamp_format(rb + rn, (int)sizeof(rb) - rn);
        rn += snprintf(rb + rn, sizeof(rb) - (size_t)rn, " b=%s%s\r\n", BERPS_BUILD_TAG, BERPS_PAYLOAD_TAG);
        berps_log(rb, rn);
      }
#endif
#if BERPS_DWT_PROBE
      /* Cumulative rather than per-interval: a lost log packet then costs
         nothing, and the reader differences whichever two samples it received.
         Rides the sync cadence (0.5-8 s), which the analysis does not care
         about for the same reason. */
      {
        static char db[176];
        berps_log_line_start(false);
        const uint64_t cy_per_us = (uint64_t)(SystemCoreClock / 1000000UL);
        int dn = snprintf(db, sizeof(db),
                          "ip=%s k=%08lX dwt pkts=%lu llo=%lu tot_us=%lu "
                          "llo_us=%lu hal_us=%lu tx_us=%lu b=%s%s\r\n",
                          ipbuf,
                          (unsigned long)key,
                          (unsigned long)g_dwt_pkts,
                          (unsigned long)g_dwt_llo,
                          (unsigned long)(g_dwt_tot_cy / cy_per_us),
                          (unsigned long)(g_dwt_llo_cy / cy_per_us),
                          (unsigned long)(g_dwt_hal_cy / cy_per_us),
                          (unsigned long)(g_dwt_tx_cy / cy_per_us),

                          BERPS_BUILD_TAG, BERPS_PAYLOAD_TAG);
#if UDP_LOG
        berps_log(db, dn);
#endif
      }
#endif

#endif
    }
  }
}
/* USER CODE END 4 */

/* USER CODE BEGIN Header_StartDefaultTask */
/**
 * @brief  Function implementing the defaultTask thread.
 * @param  argument: Not used
 * @retval None
 */
/* USER CODE END Header_StartDefaultTask */
void StartDefaultTask(void const * argument)
{
  /* init code for LWIP */
  MX_LWIP_Init();
  /* USER CODE BEGIN 5 */
  /* build must override HSE_STARTUP_TIMEOUT; fail loudly if the override is lost */
  _Static_assert(HSE_STARTUP_TIMEOUT == 5000U, "HSE_STARTUP_TIMEOUT override lost");

  berps_set_sender_task(osThreadGetId()); /* the app task is the sender */
#if UDP_LOG
  berps_log_init();
#endif
  uint8_t uid[BERPS_UID_LEN];
  berps_get_uid(uid);
  uint32_t key = berps_uid_key();
  uint8_t pri = berps_get_priority();
#if BERPS_MULTIRATE
  /* Announced from here on; the epoch plane reads it when building each
     announce, so peers converge on the new contract within one epoch. */
  berps_epoch_plane_set_period_cycles(
      (pri < 11U) ? g_period_by_prio[pri] : g_period_by_prio[10]);
#endif
#if BERPS_SEED_CONTRACT
  /* Seed the contract from the payload this node is about to generate instead
     of climbing to it at BERPS_GRAZE_CAP_US per epoch. The load tables already
     know the answer; the estimator would spend ~30 epochs rediscovering it. */
  berps_epoch_plane_set_initial_window_us(
      berps_nr_of_test_payload_packets() * BERPS_PKT_WIRE_US);
#endif

  /* previous reset was software -> Error_Handler retried (e.g. ST-LINK clock
   came up late). Report now that UART/UDP are alive. */
  if (__HAL_RCC_GET_FLAG(RCC_FLAG_SFTRST))
  {
    char b[112];
    int n = snprintf(b, sizeof(b),
                     "k=%08lX BOOT recovered from software reset\r\n",
                     (unsigned long)key);
#if UDP_LOG
    berps_log(b, n);
#endif
    if (n > 0)
    {
      berps_uart_write((uint8_t *)b, n);
    }
  }
  __HAL_RCC_CLEAR_RESET_FLAGS(); /* so the next boot's flags reflect only the next reset */

  // print MAC address once
  char b[320]; /* the :9000 status line is 240 chars and grows with its counters */
  int n = snprintf(b, sizeof(b),
                   "k=%08lX MAC %02X:%02X:%02X:%02X:%02X:%02X pri=%d build=%s %s %s %s\r\n",
                   (unsigned long)key,
                   gnetif.hwaddr[0], gnetif.hwaddr[1], gnetif.hwaddr[2],
                   gnetif.hwaddr[3], gnetif.hwaddr[4], gnetif.hwaddr[5],
                   (int)pri,
                   BERPS_BUILD_TAG, BERPS_PAYLOAD_TAG, __DATE__, __TIME__);
#if UDP_LOG
  berps_log(b, n);
#endif
  if (n > 0)
  {
    berps_uart_write((uint8_t *)b, n);
  }

#if BERPS_CAMERA
  /* Camera bonus track: probe the OV5640 over SCCB and report once.
     Harmless with nothing wired: present=0 id=0000. */
  berps_camera_init();
  n = snprintf(b, sizeof(b), "k=%08lX CAM OV5640 present=%d id=%04X\r\n",
               (unsigned long)key, (int)berps_camera_present(),
               (unsigned)berps_camera_chip_id());
#if UDP_LOG
  berps_log(b, n);
#endif
  if (n > 0)
  {
    berps_uart_write((uint8_t *)b, n);
  }
#endif

#if UDP_LOG
  /* Sink socket, payload ring and the sink's ARP entry, before the first
     slot: the first send call used to set these up inside that slot, and
     lost it (2026-09-22). */
  berps_test_payload_init();
#endif
  bool s_sink_known = false; /* the sink's MAC is in the ARP table (berps_sink_arp_refresh) */
  (void)s_sink_known;        /* without UDP_LOG there is no refresh and it stays false */
  bool s_declared = false;   /* the first demand declaration with a clock has gone out (the idle path) */
  uint32_t s_idle_passes = 0U; /* slot waits that timed out at the idle cadence, for the ARP refresh */
  (void)s_idle_passes;

  for (;;)
  {
#if !((BERPS_TICK_CENTI_US > 0U) && BERPS_SEND_TIMER_PACED)
    /* back to normal priority, whatever path the last cycle took (see the
       boost at the pre-slot wake below) */
    osThreadSetPriority(osThreadGetId(), osPriorityNormal);
#endif /* timer-paced: the sender stays at High, the :9000 printer is its own task */

    /* ask BERPS for our slot (stand-in for the future camera) */
    uint32_t remaining_us = 0;
    /* A node whose contract is zero (it advertised nothing to send) has no slot to
       wait for; it waits at the boot cadence instead, so the declaration below sees
       a change of its load within 100 ms. So does a node that has not declared yet:
       its first declaration then precedes its first announce (the announce waits
       for the next epoch boundary plus a join window, at least 157 ms after the
       clock is established; the declaration follows the clock within 100 ms), and
       a board that boots idle announces zero from the start instead of holding a
       bootstrap slot it would leave empty for an epoch. Every other node keeps the
       long wait. */
    bool idle = (berps_epoch_plane_get_duration_in_effect() == 0U) || !s_declared;
    (void)idle;
#if (BERPS_TICK_CENTI_US > 0U) && BERPS_SEND_TIMER_PACED
    /* Timer-paced sender: the slot-start interrupt wakes us, no lead and no
       spin. We wait for it and send the slot at High, above the cycle task:
       blocked, the priority costs nothing, and inside the slot we run for one
       frame's work per tick and sleep in between, so nobody is starved (t426
       starved the cycle task from High only because the loop polled). The
       wait outlasts the longest contract period (30 cycles = 990 ms). The
       sender stays at High between slots as well: the :9000 printer is its
       own task now, and the drop to Normal for it was what let the log burst
       delay the next slot of a node whose slot fills the cycle (2026-09-22). */
    osThreadSetPriority(osThreadGetId(), osPriorityHigh);
    /* Until the sink's MAC is known the wait is short, so the refresh below runs
       every 100 ms: a link that came up after berps_test_payload_init() must be
       resolved before the first slot, which follows the join by about a second. */
    bool got_slot = berps_wait_slot_open(&remaining_us, (s_sink_known && !idle) ? 1200U : 100U);
#elif BERPS_TICK_CENTI_US > 0U
    /* Two-phase wake: CH3 fires BERPS_GRID_PREP_LEAD_US before the slot,
       prep runs ahead of tick 0, then the window is taken by polling. A
       lead timeout falls back to the classic window wait, which covers the
       first cycle after boot (lead not yet registered when CH3 was armed)
       and cycles without a slot. */
    /* The lead wait must outlast the longest contract period (30 cycles =
       990 ms): with a short timeout the app spends part of each loop outside
       this wait, and a CH3 pulse landing there is destroyed by the signal
       machinery (notification bits clear on every wake) -- r011/r012:
       period-15/30 nodes built and armed their slots correctly (due= counts
       exact) yet delivered nothing. 1200 ms keeps the app parked HERE. */
#if (BERPS_WAKE_PROBE == 2) || BERPS_SENDER_WAIT_ABOVE
    /* Wait for the lead ABOVE the Normal tasks, so the wake preempts whatever
       is running instead of queueing for a time slice (BERPS_SENDER_WAIT_ABOVE;
       wake probe mode 2 measured exactly this). Blocked, the priority costs
       nothing; the loop top restores Normal. */
    osThreadSetPriority(osThreadGetId(), osPriorityAboveNormal);
#endif
    bool got_slot = berps_wait_slot(BERPS_GRID_PREP_LEAD_US, &remaining_us, 1200);
    if (got_slot)
    {
      /* Hold the CPU from the lead wake until tick 0 is decided. At normal
         priority a time slice lost to an equal-priority task (EthIf, lwIP,
         sync, status, epoch plane) made the start >= 1 tick late and shed the
         slot's last frame: t423/t424, 0.24 % of slots, ~1.15 ms late, the
         fleet's last 0.012 %. High is above the BERPS task, whose CH2 wake
         lands right here; it waits the few hundred us. Once tick 0 is decided,
         berps_test_payload_send() steps down to AboveNormal for the rest of
         the slot. */
      osThreadSetPriority(osThreadGetId(), osPriorityHigh);
      uint32_t t0 = udp_sync_get_raw_time_lo32();
      bool boosted = true;
      while (!berps_can_send(&remaining_us))
      {
        if (boosted &&
            (udp_sync_get_raw_time_lo32() - t0) > (BERPS_GRID_PREP_LEAD_US + 300U))
        {
          /* not open 300 us past the slot start: no slot is coming soon
             (joining, denied, or sync holding it), so stop holding the CPU */
          osThreadSetPriority(osThreadGetId(), osPriorityNormal);
          boosted = false;
        }
        if ((udp_sync_get_raw_time_lo32() - t0) >
            (BERPS_GRID_PREP_LEAD_US + 5000U))
        {
          g_no_window++;
          got_slot = false; /* window never opened: sync held it this cycle */
          break;
        }
      }
    }
    else
    {
      got_slot = berps_wait_slot(0, &remaining_us, 50);
    }
#else
    bool got_slot = berps_wait_slot(0, &remaining_us, 200);
#endif
    // this is where the loop beginns after wake
#if UDP_LOG
    if (!got_slot)
    {
      /* no slot lately (joining, denied, between periods, or nothing to send):
         keep the sink's ARP entry stable, so the first frame of the next slot
         does not resolve it and lose itself to the one-deep ARP queue. At the
         idle cadence only every twelfth time: the refresh takes the lwIP core
         lock, and a re-entry slot that opens while the sender waits for that
         lock starts late; every 1.2 s is the cadence every slotless node had
         before the idle path existed. */
      if (!idle || !s_sink_known || ((++s_idle_passes % 12U) == 0U))
      {
        s_sink_known = berps_sink_arp_refresh();
      }
      /* Say what we would send. Only a node whose contract is zero takes it
         (berps_epoch_plane_store_demand): the way back in for a node that
         advertised nothing, and, before the first announce, the way to announce
         zero from the start for a node that boots idle. Gated on the clock: the
         staircase table reads zero until the board has one, and that zero says
         nothing about the load. In contract units: one tick per frame on the
         grid, the frame's wire time off it. */
      if (udp_sync_clock_established())
      {
#if BERPS_TICK_CENTI_US > 0U
        berps_epoch_plane_store_demand(berps_nr_of_test_payload_packets());
#else
        berps_epoch_plane_store_demand(berps_nr_of_test_payload_packets() * BERPS_PKT_WIRE_US);
#endif
        s_declared = true;
      }
    }
#endif
    if (got_slot)
    {
#if UDP_LOG
      uint32_t offered = berps_nr_of_test_payload_packets(); /* this cycle's table value */
#if BERPS_TICK_CENTI_US == 0U
      uint32_t t_start = udp_sync_get_raw_time_lo32(); /* elapsed-us pricing */
#else
      /* The width THIS slot was opened with, for the demand report below: by the time the
         last frame is out, a cycle job that runs before the boundary may have activated the
         next contract already. */
      uint32_t served_width_dur = berps_slot_open_width_dur();
#endif
#if BERPS_SLOT_PROBE
      LD3_GPIO_Port->BSRR = LD3_Pin; /* slot occupied */
#endif
      int sent = berps_test_payload_send(); /* no-op when count is 0 */
      /* Last frame handed over: a sync burst held behind this slot may go now
         (BERPS_SYNC_AFTER_SLOT). The lead-wake build then drops back to
         Normal and yields, so the epoch plane, which is Normal too, runs at
         once instead of at the next time slice. Timer-paced, the sender keeps
         High: it is back in its slot wait a few microseconds from here and
         the epoch plane runs then; the drop was what let the :9000 burst
         delay the next slot (2026-09-22). */
      berps_epoch_plane_slot_done();
#if !((BERPS_TICK_CENTI_US > 0U) && BERPS_SEND_TIMER_PACED)
      osThreadSetPriority(osThreadGetId(), osPriorityNormal);
      osThreadYield();
#endif
#if BERPS_SLOT_PROBE
      LD3_GPIO_Port->BSRR = (uint32_t)LD3_Pin << 16; /* slot released */
#endif
      /* Demanded duration: what this cycle's load would have lasted, shed
         packets priced at wire cost. Uncensored by the deny point, so the
         contract can grow without a transmit license into the guard. The
         load table can step between the two reads, hence the guard. */
      uint32_t shed = (offered > (uint32_t)sent) ? offered - (uint32_t)sent : 0U;
#if BERPS_TICK_CENTI_US > 0U
      /* On the grid every sent frame occupies exactly one tick, so the
         demanded duration is the tick count itself. Elapsed time would only
         smear prep noise into the ceil quantizer: r004 measured est = 25
         ticks for 24 offered packets, and the phantom tick crowded a node
         out of the cycle. Zero is a value (2026-09-24): a slot in which
         nothing was offered reports no demand, and a history of zeros brings
         the contract to zero (the idle path, berps_epoch_plane.c). Until then
         the report was clamped to one tick "to keep the floor contract alive",
         which is exactly the window that stood empty every cycle on every idle
         board (t481: esl a perfect ladder). */
      {
        uint32_t dticks = (uint32_t)sent + shed;
        /* ticks in, ticks stored, ticks announced: no encoding between the
           demand and the contract exists any more (the double-ceil phantom
           tick of t094 is unrepresentable) */
        berps_epoch_plane_store_runtime_for(dticks, served_width_dur);
      }
#else
      {
        /* nothing offered: no demand, as on the grid (the elapsed time of a
           no-op send is a few microseconds, never zero) */
        uint32_t slot_us = udp_sync_get_raw_time_lo32() - t_start;
        berps_epoch_plane_store_runtime(
            (offered == 0U) ? 0U : slot_us + shed * BERPS_PKT_WIRE_US);
      }
#endif
      berps_note_slot_send(sent); /* diagnostic: taken but empty? */

#endif
    }
    /* --- status LEDs ---------------------------------------------------
       Not connected (no frame ever received): LD1 + LD2 blink together.
       Running on local time (linked, unsynced): LD1 is the mode LED.
       Running synced: LD2 is the mode LED, LD1 dark.
       The mode LED toggles once per loop pass; the pass rate makes it a
       fast blink while getting slots (a slot every cycle) and a slow blink
       when idle (the 200 ms wait timeout). */
    if (!udp_sync_clock_established())
    {
      HAL_GPIO_TogglePin(LD1_GPIO_Port, LD1_Pin);
      HAL_GPIO_TogglePin(LD2_GPIO_Port, LD2_Pin);
    }
    else if (udp_sync_is_synced())
    {
      HAL_GPIO_WritePin(LD1_GPIO_Port, LD1_Pin, GPIO_PIN_RESET);
      HAL_GPIO_TogglePin(LD2_GPIO_Port, LD2_Pin);
    }
    else
    {
      HAL_GPIO_WritePin(LD2_GPIO_Port, LD2_Pin, GPIO_PIN_RESET);
      HAL_GPIO_TogglePin(LD1_GPIO_Port, LD1_Pin);
    }
  }

  /* USER CODE END 5 */
}

 /* MPU Configuration */

void MPU_Config(void)
{
  MPU_Region_InitTypeDef MPU_InitStruct = {0};

  /* Disables the MPU */
  HAL_MPU_Disable();

  /** Initializes and configures the Region and the memory to be protected
  */
  MPU_InitStruct.Enable = MPU_REGION_ENABLE;
  MPU_InitStruct.Number = MPU_REGION_NUMBER0;
  MPU_InitStruct.BaseAddress = 0x0;
  MPU_InitStruct.Size = MPU_REGION_SIZE_4GB;
  MPU_InitStruct.SubRegionDisable = 0x87;
  MPU_InitStruct.TypeExtField = MPU_TEX_LEVEL0;
  MPU_InitStruct.AccessPermission = MPU_REGION_NO_ACCESS;
  MPU_InitStruct.DisableExec = MPU_INSTRUCTION_ACCESS_DISABLE;
  MPU_InitStruct.IsShareable = MPU_ACCESS_SHAREABLE;
  MPU_InitStruct.IsCacheable = MPU_ACCESS_NOT_CACHEABLE;
  MPU_InitStruct.IsBufferable = MPU_ACCESS_NOT_BUFFERABLE;

  HAL_MPU_ConfigRegion(&MPU_InitStruct);

  /** Initializes and configures the Region and the memory to be protected
  */
  MPU_InitStruct.Number = MPU_REGION_NUMBER1;
  MPU_InitStruct.BaseAddress = 0x20040000;
  MPU_InitStruct.Size = MPU_REGION_SIZE_128KB;
  MPU_InitStruct.SubRegionDisable = 0x0;
  MPU_InitStruct.TypeExtField = MPU_TEX_LEVEL1;
  MPU_InitStruct.AccessPermission = MPU_REGION_FULL_ACCESS;

  HAL_MPU_ConfigRegion(&MPU_InitStruct);
  /* Enables the MPU */
  HAL_MPU_Enable(MPU_PRIVILEGED_DEFAULT);

}

/**
  * @brief  Period elapsed callback in non blocking mode
  * @note   This function is called  when TIM6 interrupt took place, inside
  * HAL_TIM_IRQHandler(). It makes a direct call to HAL_IncTick() to increment
  * a global variable "uwTick" used as application time base.
  * @param  htim : TIM handle
  * @retval None
  */
void HAL_TIM_PeriodElapsedCallback(TIM_HandleTypeDef *htim)
{
  /* USER CODE BEGIN Callback 0 */

  /* USER CODE END Callback 0 */
  if (htim->Instance == TIM6)
  {
    HAL_IncTick();
  }
  /* USER CODE BEGIN Callback 1 */

  /* USER CODE END Callback 1 */
}

/**
  * @brief  This function is executed in case of error occurrence.
  * @retval None
  */
void Error_Handler(void)
{
  /* USER CODE BEGIN Error_Handler_Debug */
  /* User can add his own implementation to report the HAL error return state */
  /* Best-effort UART note (no-op if UART isn't up yet, e.g. a clock failure in
     SystemClock_Config before MX_USART2_UART_Init). Do NOT __disable_irq()
     first: HAL_UART_Transmit needs SysTick for its timeout. The durable report
     is emitted after recovery via the RCC_FLAG_SFTRST check at boot. */
  const char msg[] = "ERR: Error_Handler -> reset\r\n";
  HAL_UART_Transmit(&huart2, (uint8_t *)msg, sizeof(msg) - 1, 50);
  NVIC_SystemReset(); /* retry from reset (e.g. ST-LINK clock not up yet) */
  while (1)
  {
  } /* unreachable; reset is immediate */
  /* USER CODE END Error_Handler_Debug */
}
#ifdef USE_FULL_ASSERT
/**
  * @brief  Reports the name of the source file and the source line number
  *         where the assert_param error has occurred.
  * @param  file: pointer to the source file name
  * @param  line: assert_param error line source number
  * @retval None
  */
void assert_failed(uint8_t *file, uint32_t line)
{
  /* USER CODE BEGIN 6 */
  /* User can add his own implementation to report the file name and line number,
     ex: printf("Wrong parameters value: file %s on line %d\r\n", file, line) */
  /* USER CODE END 6 */
}
#endif /* USE_FULL_ASSERT */
