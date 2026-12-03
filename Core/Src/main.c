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
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "lwip/etharp.h"
#include "lwip/tcpip.h"
#include "berps_protocol.h"
#include "berps_task.h"
#include "berps_status.h"
#include "berps_bench.h"
#if BERPS_BENCH
#include "berps_bench.c" /* compiled in here: the generated makefiles do not list it */
#endif
#include "udp_sync.h"
#include "berps_epoch_plane.h"
#include "berps_membership.h"
#include "berps_announce_fifo.h"
#include "berps_camera.h"

#include <stdio.h>
#include <string.h>

extern struct netif gnetif;

/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN PTD */

/* USER CODE END PTD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */
/**
 * @brief FreeRTOS stack-overflow hook: stop here with the culprit's name in pcTaskName.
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

/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/

TIM_HandleTypeDef htim2;

UART_HandleTypeDef huart2;

PCD_HandleTypeDef hpcd_USB_OTG_FS;

osThreadId defaultTaskHandle;
/* USER CODE BEGIN PV */
osThreadId berpsTaskHandle;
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
static void berps_log_task(void const *argument);
/* USER CODE END PFP */

/* Private user code ---------------------------------------------------------*/
/* USER CODE BEGIN 0 */

#if BERPS_DWT_PROBE
/* send-path cost probe: cycle counts of the stack and driver legs of a data frame */
volatile uint32_t g_dwt_gate = 0U;
volatile uint32_t g_dwt_pkts = 0U;
volatile uint32_t g_dwt_llo = 0U;
volatile uint64_t g_dwt_tot_cy = 0U;
volatile uint64_t g_dwt_llo_cy = 0U;
volatile uint64_t g_dwt_hal_cy = 0U;
volatile uint64_t g_dwt_tx_cy = 0U;
#endif

#if BERPS_USER_TASK
/* What the stand-in for user code got. Each counter is one 32-bit word written by the user
   task only; microseconds, cumulative, except gap_max, which the log task clears per line. */
#define BERPS_USER_GAP_BINS 10U
static const uint32_t k_user_gap_edge_us[BERPS_USER_GAP_BINS - 1U] = {
    10U, 50U, 100U, 250U, 500U, 1000U, 2000U, 4000U, 8000U};
static volatile uint32_t g_user_run_us = 0U;
static volatile uint32_t g_user_gap_us = 0U;
static volatile uint32_t g_user_gaps = 0U;
static volatile uint32_t g_user_gap_max_us = 0U;
static volatile uint32_t g_user_gap_bin[BERPS_USER_GAP_BINS];

/**
 * @brief Stand-in for user code: spins at idle priority and books its own CPU time.
 *
 * Reads the cycle counter in a tight loop. Two reads less than 1 us apart: the loop ran
 * undisturbed, the time is its own. More: something else had the core; the gap is booked as
 * a lock-out (total, count, maximum, histogram).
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
      /* the bookkeeping above is this task's own time */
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
#if BERPS_BENCH
  berps_bench_run(); /* times the schedule derivation, prints, halts */
#endif
#if BERPS_HELLO == 1
  /* clock tree and GPIO only: no RTOS, no network */
  for (;;)
  {
    HAL_GPIO_TogglePin(LD2_GPIO_Port, LD2_Pin);
    HAL_Delay(250);
  }
#endif
#if BERPS_HELLO == 4
  /* as BERPS_HELLO 1, but the core sleeps between ticks */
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

  /* The tasks of a node and their priorities:
       sender (defaultTask)  High         sends the node's slot; blocked between slots and ticks
       cycle task            AboveNormal  one job per cycle at the lead point
       sync worker           Normal       NTP bursts
       epoch task            Normal       announces, sync admission
       status, log           Normal       introspection
       user task             Idle         stand-in for user code (BERPS_USER_TASK) */
  osThreadDef(berpsTask, berps_task, osPriorityAboveNormal, 0, 512);
  berpsTaskHandle = osThreadCreate(osThread(berpsTask), NULL);

  osThreadDef(syncTask, udp_sync_worker, osPriorityNormal, 0, 640);
  osThreadCreate(osThread(syncTask), NULL);

  osThreadDef(epochPlaneTask, berps_epoch_plane_task, osPriorityNormal, 0, 512);
  osThreadCreate(osThread(epochPlaneTask), NULL);

  osThreadDef(statusTask, berps_status_task, osPriorityNormal, 0, 512);
  berps_status_uart_rx_init();
  osThreadCreate(osThread(statusTask), NULL);

  osThreadDef(logTask, berps_log_task, osPriorityNormal, 0, 512);
  osThreadCreate(osThread(logTask), NULL);

#if BERPS_USER_TASK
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
  /* CH4: cycle boundary and lead point. Same timing mode as CH1-3; all four are armed at
     run time through DIER. */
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

/**
 * @brief Write to the debug UART (shared by several tasks).
 *
 * @param buf text.
 * @param len its length.
 */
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

/* ====================================================================================
 * The application stand-in. BERPS itself ends at the send window; what follows is the
 * test application of the bench: a load profile that says how many frames the node wants
 * to send per slot, a sender that puts them on the tick lattice, and the log stream.
 * ==================================================================================== */

/* ------------------------------------------------------------------ the :9000 log socket */

#define BERPS_LOG_PORT 9000

static int g_log_sock = -1;
static struct sockaddr_in g_log_addr;

/** @brief Open the broadcast socket of the :9000 log stream. */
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
  g_log_addr.sin_addr.s_addr = inet_addr(BERPS_BCAST_IP);
}

/**
 * @brief Send one log line. The buffer must stay untouched until the frame has left: the
 *        stack sends it without copying.
 *
 * @param s   the line.
 * @param len its length.
 */
static void berps_log(const char *s, int len)
{
  if (g_log_sock >= 0 && len > 0)
  {
    sendto(g_log_sock, s, len, 0, (struct sockaddr *)&g_log_addr, sizeof(g_log_addr));
  }
}

/* ------------------------------------------------------------------ the load profile */

#define BERPS_LOAD_QUIET 0   /* nothing                                      tag Q   */
#define BERPS_LOAD_RAMP 1    /* triangle 1..RAMP_MAX_PKTS, fleet in step     tag L   */
#define BERPS_LOAD_FIXED 2   /* BERPS_LOAD_PCT percent of the fair share     tag F90 */
#define BERPS_LOAD_GRADED 3  /* a fixed count per priority                   tag G   */
#define BERPS_LOAD_BREATHE 4 /* graded, the top three breathing, a greedy low priority  tag B */

#ifndef BERPS_LOAD_MODE
#define BERPS_LOAD_MODE BERPS_LOAD_RAMP
#endif
#ifndef BERPS_LOAD_PCT
#define BERPS_LOAD_PCT 90 /* FIXED only */
#endif
#ifndef BERPS_TOPUP_N
#define BERPS_TOPUP_N 0U /* FIXED only: the N highest priorities send one frame more */
#endif
#ifndef BERPS_STAGGER_S
#define BERPS_STAGGER_S 0U /* priority N offers nothing for its first N * BERPS_STAGGER_S seconds */
#endif
#ifndef BERPS_FLEET_N
#define BERPS_FLEET_N 7U /* nodes the fair share is divided by */
#endif
#ifndef BERPS_MULTIRATE
#define BERPS_MULTIRATE 0 /* 1: each priority announces the period of the table below */
#endif
#ifndef BERPS_SEED_CONTRACT
#define BERPS_SEED_CONTRACT 0 /* 1: the first contract asks for the profile's width at once */
#endif
#ifndef BERPS_RAMP_PERIOD_S
#define BERPS_RAMP_PERIOD_S 7200ULL
#endif

#if BERPS_MULTIRATE
#ifndef BERPS_PERIOD_TAIL
#define BERPS_PERIOD_TAIL 30
#endif
static const uint16_t g_period_by_prio[11] = {1, 1, 2, 3, 3, 15, BERPS_PERIOD_TAIL, 3, 3, 15, 30};
#endif

/* Cost of one frame the tables are calibrated against: the wire time at -Os, the slower
   send path at -O0. Each build therefore has its own tables, at the same share of the cycle. */
#ifdef __OPTIMIZE_SIZE__
#define BERPS_PKT_WIRE_US 123U
#else
#define BERPS_PKT_WIRE_US 190U
#endif
#define BERPS_FAIR_PKTS (BERPS_CYCLE_US / BERPS_FLEET_N / BERPS_PKT_WIRE_US)

/* a full frame of 1538 bytes takes 123.04 us at 100 Mbit/s */
_Static_assert(BERPS_TICK_CENTI_US > 12304U, "the tick must exceed the frame's wire time");

#if BERPS_LOAD_MODE == BERPS_LOAD_QUIET
#define BERPS_PAYLOAD_TAG "Q"
#elif BERPS_LOAD_MODE == BERPS_LOAD_RAMP
#define BERPS_PAYLOAD_TAG "L"
#elif BERPS_LOAD_MODE == BERPS_LOAD_FIXED
#define BERPS_PAYLOAD_TAG "F" BERPS_STR(BERPS_LOAD_PCT)
#elif BERPS_LOAD_MODE == BERPS_LOAD_GRADED
#define BERPS_PAYLOAD_TAG "G"
#else
#define BERPS_PAYLOAD_TAG "B"
#endif

#if BERPS_LOAD_MODE == BERPS_LOAD_GRADED
#ifdef __OPTIMIZE_SIZE__
static const uint8_t g_pkts_by_prio[11] = {83, 57, 40, 25, 14, 8, 2, 4, 3, 2, 1};
#else
static const uint8_t g_pkts_by_prio[11] = {54, 37, 26, 16, 9, 5, 1, 3, 2, 1, 1};
#endif
#endif

#if BERPS_LOAD_MODE == BERPS_LOAD_BREATHE
/* The table fills the 268 ticks of the cycle; priorities 0..2 swing it by +-BERPS_BREATHE_AMP
   frames each over a minute, so the fleet breathes from 87 % to 113 % and the lowest
   priorities are shed at every peak. Priority 6 is the greedy one. */
#ifdef __OPTIMIZE_SIZE__
static const uint8_t g_pkts_by_prio[11] = {73, 57, 46, 7, 4, 2, 67, 5, 4, 2, 1};
#define BERPS_BREATHE_AMP 12
#else
static const uint8_t g_pkts_by_prio[11] = {47, 38, 30, 5, 2, 1, 44, 4, 2, 1, 1};
#define BERPS_BREATHE_AMP 8
#endif
#define BERPS_BREATHE_PERIOD_US 60000000ULL

/**
 * @brief Frames to add at this point of the breathing minute.
 *
 * A triangle on the shared clock: -AMP at the minute boundary, +AMP at its middle.
 *
 * @return delta in [-BERPS_BREATHE_AMP, +BERPS_BREATHE_AMP].
 */
static int32_t berps_breathe_delta(void)
{
  uint64_t phase = udp_sync_get_corrected_time_us() % BERPS_BREATHE_PERIOD_US;
  uint64_t half = BERPS_BREATHE_PERIOD_US / 2ULL;
  if (phase < half)
  {
    return (int32_t)((2 * BERPS_BREATHE_AMP * phase) / half) - BERPS_BREATHE_AMP;
  }
  return BERPS_BREATHE_AMP - (int32_t)((2 * BERPS_BREATHE_AMP * (phase - half)) / half);
}
#endif

#define RAMP_MIN_PKTS 1U
#ifdef __OPTIMIZE_SIZE__
#define RAMP_MAX_PKTS 278U /* 104 % of the 268 ticks of a cycle */
#else
#define RAMP_MAX_PKTS 180U
#endif
#define RAMP_PERIOD (BERPS_RAMP_PERIOD_S * 1000000ULL)

#if BERPS_STAGGER_S > 0U
/**
 * @brief Has this board's staggered start come?
 *
 * Counts from the board's first call with a clock; priority N starts after
 * N * BERPS_STAGGER_S s. On the raw timer: the shared clock may change its time line.
 */
static bool berps_stagger_started(void)
{
  static uint64_t t0 = 0;
  if (!udp_sync_has_clock())
  {
    return false;
  }
  uint64_t now = udp_sync_get_raw_time_us();
  if (t0 == 0U)
  {
    t0 = now;
  }
  return (now - t0) >= (uint64_t)berps_get_priority() * BERPS_STAGGER_S * 1000000ULL;
}
#endif

/**
 * @brief Frames the application wants to send in a slot now, per BERPS_LOAD_MODE.
 *
 * @return frame count; 0 in QUIET, before a staggered start, and on a board that is not in
 *         the node list (priority 255): such a board has nothing to send, it can serve time.
 */
static uint32_t berps_nr_of_test_payload_packets(void)
{
  if (berps_get_priority() == 255U)
  {
    return 0U;
  }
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
    pkts += 1U;
  }
  return (pkts < 1U) ? 1U : pkts;

#elif BERPS_LOAD_MODE == BERPS_LOAD_GRADED
  uint8_t pri = berps_get_priority();
  uint8_t pkts = (pri < 11U) ? g_pkts_by_prio[pri] : g_pkts_by_prio[10];
  return (pkts < 1U) ? 1U : (uint32_t)pkts;

#else /* BERPS_LOAD_BREATHE */
  uint8_t pri = berps_get_priority();
  int32_t pkts = (pri < 11U) ? g_pkts_by_prio[pri] : g_pkts_by_prio[10];
  if (pri <= 2U)
  {
    pkts += berps_breathe_delta();
  }
  return (pkts < 1) ? 1U : (uint32_t)pkts;
#endif
}

/* ------------------------------------------------------------------ the data frames */

#define BERPS_TEST_SINK_PORT 9001
#define BERPS_TEST_CHUNK 1472 /* one full frame: 1500 - 20 IP - 8 UDP */

/* Layout of a data frame's payload (little endian):
     0  u32  UID key of the sender          16  u64  cycle of the schedule digest
     4  u32  sequence number                24  u32  schedule digest
     8  u64  send time, corrected clock     28  ...  schedule blob, then zeros          */
#define PAYLOAD_OFF_SEQ 4
#define PAYLOAD_OFF_TX_TIME 8
#define PAYLOAD_OFF_DIGEST_CYCLE 16
#define PAYLOAD_OFF_DIGEST 24
#define PAYLOAD_OFF_BLOB 28

static int g_tx_sock = -1;
static struct sockaddr_in g_tx_dst;

/* The stack sends a buffer without copying it, so a buffer must stay untouched until its
   frame has left the descriptor ring. With one buffer more than the ring has descriptors,
   the buffer being rewritten is never one still in flight. */
#define BERPS_TX_RING_N (ETH_TX_DESC_CNT + 1U)
static uint8_t g_tx_ring[BERPS_TX_RING_N][BERPS_TEST_CHUNK]
    __attribute__((section(".dma_nc"), aligned(32)));

/* Frames a slot planned and did not send, by the exit that dropped them; and late starts. */
static uint32_t g_shed_window = 0U;      /* the window closed */
static uint32_t g_shed_border = 0U;      /* the next tick would cross the slot's end */
static uint32_t g_shed_ring = 0U;        /* the stack refused the frame */
static uint32_t g_unsent_ticks = 0U;     /* ticks of a slot that carried no frame although one was offered */
static uint32_t g_late_slots = 0U;       /* slots whose first frame missed tick 0 */
static uint32_t g_late_us_max = 0U;      /* the latest such start, microseconds past tick 0 */
static uint32_t g_first_after_sync = 0U; /* slots that were the first after a sync result */
static uint32_t g_late_after_sync = 0U;  /* ... and late */

/**
 * @brief Keep the sink's MAC address in the ARP table.
 *
 * The stack queues only one frame per unresolved address, so the first data frames of a
 * slot would be lost if the sink had to be resolved then. Asks when the entry is missing,
 * and every 120 s anyway, since an unused entry expires.
 *
 * @return true if the sink's address is in the table.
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
  if (netif_is_link_up(&gnetif))
  {
    uint32_t now = osKernelSysTick();
    known = (etharp_find_addr(&gnetif, &sink, &mac, &ip) >= 0);
    if (!known || ((now - s_last_request) > 120000U))
    {
      (void)etharp_request(&gnetif, &sink);
      s_last_request = now;
    }
  }
  UNLOCK_TCPIP_CORE();
  return known;
}

/** @brief Open the sink socket and prepare the frame buffers, before the first slot. */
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

  /* the section is not zeroed at start-up; the UID key never changes */
  memset(g_tx_ring, 0, sizeof(g_tx_ring));
  uint32_t key = berps_uid_key();
  for (uint32_t i = 0; i < BERPS_TX_RING_N; i++)
  {
    memcpy(g_tx_ring[i], &key, 4);
  }
  (void)berps_sink_arp_refresh();
}

/**
 * @brief Book how a slot started: on tick 0 or late, and whether it was the first after a sync.
 *
 * @param first_tick   the tick the slot's first frame takes.
 * @param slot_start   raw time of tick 0.
 */
static void berps_slot_start_book(uint32_t first_tick, uint32_t slot_start)
{
  static uint32_t s_sync_seen = 0U;
  uint32_t sync_now = udp_sync_result_seq();
  bool first_after_sync = (sync_now != s_sync_seen);
  s_sync_seen = sync_now;
  if (first_after_sync)
  {
    g_first_after_sync++;
  }
  if (first_tick > 0U)
  {
    uint32_t late_us = udp_sync_get_raw_time_lo32() - slot_start;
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

/**
 * @brief Send the open slot: one frame per tick until the offered frames or the slot run out.
 *
 * Frame k leaves at slot start + k ticks. The sender sleeps until each tick (TIM2 CH3); a
 * tick that has passed is sent at once, so lateness never adds up. The slot ends early when
 * the window closes, when the next tick would cross the slot's end, or when the stack
 * refuses a frame; what was not sent is counted by its exit.
 *
 * @return frames sent.
 */
static int berps_test_payload_send(void)
{
  static uint32_t seq = 0;
  static uint32_t ring_i = 0;
  static uint8_t blob[BERPS_SCHED_BLOB_MAX];

  if (g_tx_sock < 0)
  {
    return 0;
  }
  int remaining = (int)berps_nr_of_test_payload_packets();
  int sent = 0;
  uint64_t digest_cycle;
  uint32_t digest;
  uint16_t blob_len;
  berps_get_schedule_digest(&digest_cycle, &digest, blob, &blob_len);

  uint32_t slot_start = berps_slot_start_lo32();
  uint32_t width_centi_us = BERPS_TICKS_TO_CENTI_US(berps_slot_open_width_ticks());
  uint32_t tick = ((udp_sync_get_raw_time_lo32() - slot_start) * 100U) / BERPS_TICK_CENTI_US;
  uint32_t offered_ticks = width_centi_us / BERPS_TICK_CENTI_US;
  if (offered_ticks > (uint32_t)remaining)
  {
    offered_ticks = (uint32_t)remaining;
  }
  berps_slot_start_book(tick, slot_start);

  while (remaining > 0)
  {
    if (!berps_can_send(NULL))
    {
      g_shed_window += (uint32_t)remaining;
      break;
    }
    if (((tick + 1U) * BERPS_TICK_CENTI_US) > width_centi_us)
    {
      g_shed_border += (uint32_t)remaining;
      break;
    }
    berps_sender_tick_wait(slot_start + (tick * BERPS_TICK_CENTI_US + 50U) / 100U);
    tick++;

    uint8_t *buf = g_tx_ring[ring_i];
    memcpy(buf + PAYLOAD_OFF_SEQ, &seq, 4);
    memcpy(buf + PAYLOAD_OFF_DIGEST_CYCLE, &digest_cycle, 8);
    memcpy(buf + PAYLOAD_OFF_DIGEST, &digest, 4);
    memcpy(buf + PAYLOAD_OFF_BLOB, blob, blob_len);
    uint64_t tx_us = udp_sync_get_corrected_time_us(); /* last, right before the hand-over */
    memcpy(buf + PAYLOAD_OFF_TX_TIME, &tx_us, 8);
#if BERPS_DWT_PROBE
    uint32_t t_send = BERPS_DWT_NOW();
    g_dwt_gate = 1U;
#endif
    int rc = sendto(g_tx_sock, buf, BERPS_TEST_CHUNK, 0,
                    (struct sockaddr *)&g_tx_dst, sizeof(g_tx_dst));
#if BERPS_DWT_PROBE
    g_dwt_gate = 0U;
    if (rc >= 0)
    {
      g_dwt_tot_cy += (uint64_t)(BERPS_DWT_NOW() - t_send);
      g_dwt_pkts++;
    }
#endif
    if (rc < 0)
    {
      g_shed_ring += (uint32_t)remaining;
      break;
    }
    /* a refused frame keeps its sequence number: a gap at the sink is a frame lost on the wire */
    seq++;
    ring_i = (ring_i + 1U) % BERPS_TX_RING_N;
    sent++;
    remaining--;
  }
  if (offered_ticks > (uint32_t)sent)
  {
    g_unsent_ticks += offered_ticks - (uint32_t)sent;
  }
  return sent;
}

/* ------------------------------------------------------------------ the :9000 log task */

/* a log line is held back when the node's own slot opens within this many microseconds */
static const uint32_t k_log_slot_lead_us = 600U;
/* least spacing of two log sets: the sync ladder's top interval */
static const uint32_t k_log_set_period_ms = 8000U;

/**
 * @brief Before each log line: start it on a fresh kernel tick, and not inside the own slot.
 *
 * One line per tick, so the user task runs between lines. A line whose frame would fall into
 * the node's own slot waits until the slot is over; a node whose slot leaves no room for
 * that prints at once.
 *
 * @param first true for the first line of a set.
 */
static void berps_log_line_start(bool first)
{
  if (!first)
  {
    osDelay(1);
  }
  uint32_t width = BERPS_TICKS_TO_US(berps_epoch_plane_get_duration_in_effect());
  if ((width == 0U) || ((width + 2000U + k_log_slot_lead_us) > BERPS_CYCLE_US))
  {
    return;
  }
  uint64_t now = udp_sync_get_corrected_time_us();
  uint64_t start = (now / (uint64_t)BERPS_CYCLE_US) * (uint64_t)BERPS_CYCLE_US +
                   (uint64_t)berps_own_slot_offset_us();
  uint64_t release = start + (uint64_t)width;

  if (release <= now)
  {
    start += BERPS_CYCLE_US;
    release += BERPS_CYCLE_US;
  }
  if (start > now + (uint64_t)k_log_slot_lead_us)
  {
    return;
  }
  osDelay((uint32_t)((release - now) / 1000U) + 2U);
}

/**
 * @brief The log task: one set of lines on the :9000 stream per published sync result.
 *
 * The status line, then the probe lines of the build (wake, pass, user, rxs, dwt). Every
 * counter is cumulative, so a lost line costs nothing. After a change of
 * time server the nodes sync more often for a while; the log keeps to one set per
 * k_log_set_period_ms, so it takes no more of the sink's port than in steady state.
 * Fields of the status line:
 *
 *   ip k cnt      address, UID key, lines since boot
 *   sync hookmiss answered bursts; replies the receive hook did not stamp
 *   off           clock offset, us
 *   rtt margin rtt5 doff   last burst: best round trip, spread, best of the first five,
 *                 offset difference to the first five
 *   sdur          duration of the last complete burst, us
 *   dslot         slot width in effect, ticks
 *   n             exchanges answered / attempted
 *   esl           slots opened that carried no frame
 *   stale fut     announces rejected for an old / a future epoch
 *   qdrop         announces the arrival queue refused
 *   b             build tag and load tag
 *   shw shb shr   frames not sent: window closed / slot end / stack refused
 *   late lmax     slots that missed tick 0, the latest in us
 *   fsy lsy       slots first after a sync result, and of those late
 *   sovl          slots sent while a sync burst was in flight
 *   uns           ticks of granted slots that carried no frame although one was offered
 *   skp           windows that had closed again before the sender came round
 *   zw            cycles in which the node was listed with width zero
 *   tsrc          clock source: 0 none yet, 1 the given time server, 2 a member's time
 *                 server, 3 the node's own timer, 4 a server clock that was given up
 *   tsrv          time-server status the node declares (0 = it does not serve)
 *   tsip          last octet of the server the node asks, 0 = nobody
 *   tsn tsm       requests the node's time server has answered / left unanswered for
 *                 want of an arrival stamp
 *   tsh           sync bursts held behind the data slot of the member that was asked
 *   tchg          the node's part in a change of the fleet's time: 0 none, 1 it leads (2 with
 *                 its flag up), 3 it follows (4 with its flag up), 5 it has noticed a step of
 *                 the given server's time
 *   tcn           steps of such a change the node has added to its clock
 *   lts nowin lign  reserved keys of the line format, always 0
 *
 * @param argument unused.
 */
static void berps_log_task(void const *argument)
{
  (void)argument;
  uint32_t key = berps_uid_key();
  uint32_t last_sync_seq = 0;
  uint32_t last_set_tick = 0;
  uint32_t log_cnt = 0;
  static char b[448];

  for (;;)
  {
    osDelay(20);
    uint32_t seq = udp_sync_result_seq();
    if (seq == last_sync_seq)
    {
      continue;
    }
    last_sync_seq = seq;
    if ((log_cnt > 0U) && ((osKernelSysTick() - last_set_tick) < k_log_set_period_ms))
    {
      continue;
    }
    last_set_tick = osKernelSysTick();

    berps_log_line_start(true);
    char ipbuf[16];
    ip4addr_ntoa_r(netif_ip4_addr(&gnetif), ipbuf, sizeof(ipbuf));
    int n = snprintf(b, sizeof(b),
                     "ip=%s k=%08lX cnt=%lu sync=%lu hookmiss=%lu off=%ld rtt=%ld margin=%ld rtt5=%ld doff=%ld sdur=%lu dslot=%lu n=%d/%d esl=%lu lts=%lu stale=%lu fut=%lu qdrop=%lu b=%s%s shw=%lu shb=%lu shr=%lu late=%lu fsy=%lu lsy=%lu lmax=%lu nowin=%lu lign=%lu sovl=%lu uns=%lu skp=%lu zw=%lu tsrc=%u tsrv=%u tsip=%u tsn=%lu tsm=%lu tsh=%lu tchg=%u tcn=%lu \r\n",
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
                     (unsigned long)udp_sync_last_burst_duration_us(),
                     (unsigned long)berps_epoch_plane_get_duration_in_effect(),
                     udp_sync_last_n(),
                     SYNC_ROUNDTRIPS,
                     (unsigned long)berps_slots_empty(),
                     0UL,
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
                     0UL,
                     0UL,
                     (unsigned long)berps_slots_over_sync(),
                     (unsigned long)g_unsent_ticks,
                     (unsigned long)berps_slots_missed_closed(),
                     (unsigned long)berps_get_zero_width_count(),
                     (unsigned)udp_sync_clock_source(),
                     (unsigned)udp_sync_time_server_status(),
                     (unsigned)udp_sync_server_host(),
                     (unsigned long)udp_sync_requests_served(),
                     (unsigned long)udp_sync_request_stamp_miss_count(),
                     (unsigned long)berps_epoch_plane_get_held_for_server(),
                     (unsigned)udp_sync_change_state(),
                     (unsigned long)udp_sync_changes_done());
    if (n >= (int)sizeof(b))
    {
      n = (int)sizeof(b) - 1;
    }
    berps_log(b, n);

#if BERPS_WAKE_PROBE
    {
      /* one buffer per line: the previous line may still be in the transmit ring */
      static char wb[520];
      static char pb[520];
      berps_log_line_start(false);
      int wn = snprintf(wb, sizeof(wb), "ip=%s k=%08lX wake mode=%d", ipbuf,
                        (unsigned long)key, (int)BERPS_WAKE_PROBE);
      wn += berps_wake_probe_format(wb + wn, (int)sizeof(wb) - wn);
      wn += snprintf(wb + wn, sizeof(wb) - (size_t)wn, " b=%s%s\r\n", BERPS_BUILD_TAG, BERPS_PAYLOAD_TAG);
      berps_log(wb, wn);

      berps_log_line_start(false);
      wn = snprintf(pb, sizeof(pb), "ip=%s k=%08lX pass", ipbuf, (unsigned long)key);
      wn += berps_pass_probe_format(pb + wn, (int)sizeof(pb) - wn);
      wn += snprintf(pb + wn, sizeof(pb) - (size_t)wn, " b=%s%s\r\n", BERPS_BUILD_TAG, BERPS_PAYLOAD_TAG);
      berps_log(pb, wn);
    }
#endif
#if BERPS_USER_TASK
    {
      /* run/gap: what the user task got and was locked out for; heap: free now / at its
         lowest; irq: the NVIC levels of TIM2 / ETH / USART2 */
      static char ub[300];
      berps_log_line_start(false);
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
    {
      static char rb[420];
      berps_log_line_start(false);
      int rn = snprintf(rb, sizeof(rb), "ip=%s k=%08lX rxs", ipbuf, (unsigned long)key);
      rn += udp_sync_rx_stamp_format(rb + rn, (int)sizeof(rb) - rn);
      rn += snprintf(rb + rn, sizeof(rb) - (size_t)rn, " b=%s%s\r\n", BERPS_BUILD_TAG, BERPS_PAYLOAD_TAG);
      berps_log(rb, rn);
    }
#if BERPS_DWT_PROBE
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
      berps_log(db, dn);
    }
#endif
  }
}

/* ------------------------------------------------------------------ the sender, step by step */

/**
 * @brief Sender step: report once at start-up who this board is (log stream and UART).
 *
 * @param key UID key of the board.
 * @param pri its priority.
 */
static void sender_report_boot(uint32_t key, uint8_t pri)
{
  static char b[320]; /* static: a queued log frame points into it */
  int n;
  if (__HAL_RCC_GET_FLAG(RCC_FLAG_SFTRST))
  {
    n = snprintf(b, sizeof(b), "k=%08lX BOOT recovered from software reset\r\n", (unsigned long)key);
    berps_log(b, n);
    if (n > 0)
    {
      berps_uart_write((uint8_t *)b, n);
    }
  }
  __HAL_RCC_CLEAR_RESET_FLAGS();

  n = snprintf(b, sizeof(b),
               "k=%08lX MAC %02X:%02X:%02X:%02X:%02X:%02X pri=%d build=%s %s %s %s\r\n",
               (unsigned long)key,
               gnetif.hwaddr[0], gnetif.hwaddr[1], gnetif.hwaddr[2],
               gnetif.hwaddr[3], gnetif.hwaddr[4], gnetif.hwaddr[5],
               (int)pri,
               BERPS_BUILD_TAG, BERPS_PAYLOAD_TAG, __DATE__, __TIME__);
  berps_log(b, n);
  if (n > 0)
  {
    berps_uart_write((uint8_t *)b, n);
  }

#if BERPS_CAMERA
  berps_camera_init();
  n = snprintf(b, sizeof(b), "k=%08lX CAM OV5640 present=%d id=%04X\r\n",
               (unsigned long)key, (int)berps_camera_present(),
               (unsigned)berps_camera_chip_id());
  berps_log(b, n);
  if (n > 0)
  {
    berps_uart_write((uint8_t *)b, n);
  }
#endif
}

/**
 * @brief Sender step: serve the open slot and report its demand.
 *
 * The demand is what the application wanted: frames sent plus frames shed, one tick each,
 * measured against the width the slot was opened with. A held sync burst is released as
 * soon as the last frame is handed over.
 */
static void sender_serve_slot(void)
{
  uint32_t offered = berps_nr_of_test_payload_packets();
  uint32_t served_width = berps_slot_open_width_ticks();
#if BERPS_SLOT_PROBE
  LD3_GPIO_Port->BSRR = LD3_Pin;
#endif
  int sent = berps_test_payload_send();
  berps_epoch_plane_slot_done();
#if BERPS_SLOT_PROBE
  LD3_GPIO_Port->BSRR = (uint32_t)LD3_Pin << 16;
#endif
  uint32_t shed = (offered > (uint32_t)sent) ? offered - (uint32_t)sent : 0U;
  berps_epoch_plane_report_served((uint32_t)sent + shed, served_width);
  berps_note_slot_send(sent);
}

/**
 * @brief Sender step: show the clock state on the LEDs, one toggle per pass.
 *
 * No clock yet: LD1 and LD2 blink together. Synced to a time server (the given one or a
 * member's): LD2. Everything else (own clock, server clock given up): LD1.
 */
static void sender_show_leds(void)
{
  if (!udp_sync_startup_done())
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
  /* The sender: the stand-in for the application's sending side.

       wait for a new send window --opened--> serve the slot --> report its demand
                |
              timeout (no slot: joining, denied, not due, nothing to send)
                v
       keep the sink's ARP entry alive, declare what would be sent

     It runs at High: blocked between slots and between ticks, it costs nothing, and its
     wakes preempt everything else. */
  _Static_assert(HSE_STARTUP_TIMEOUT == 5000U, "HSE_STARTUP_TIMEOUT override lost");

  berps_set_sender_task(osThreadGetId());
  berps_log_init();
  uint8_t pri = berps_get_priority();
#if BERPS_MULTIRATE
  berps_epoch_plane_set_period_cycles((pri < 11U) ? g_period_by_prio[pri] : g_period_by_prio[10]);
#endif
#if BERPS_SEED_CONTRACT
  berps_epoch_plane_set_initial_width_us(berps_nr_of_test_payload_packets() * BERPS_PKT_WIRE_US);
#endif
  sender_report_boot(berps_uid_key(), pri);
  berps_test_payload_init();

  bool sink_known = false;    /* the sink's MAC address is in the ARP table */
  bool declared = false;      /* the first demand declaration with a clock has gone out */
  uint32_t idle_passes = 0U;

  osThreadSetPriority(osThreadGetId(), osPriorityHigh);
  for (;;)
  {
    /* A node without a slot for lack of demand, or one that has not declared yet, checks
       its load every 100 ms; so does one that still has to resolve the sink. Everyone else
       waits longer than the longest contract period (30 cycles). */
    bool idle = (berps_epoch_plane_get_duration_in_effect() == 0U) || !declared;
    if (berps_wait_slot_open(NULL, (sink_known && !idle) ? 1200U : 100U))
    {
      sender_serve_slot();
    }
    else
    {
      /* at the idle cadence only every twelfth pass: the refresh takes the stack's lock */
      if (!idle || !sink_known || ((++idle_passes % 12U) == 0U))
      {
        sink_known = berps_sink_arp_refresh();
      }
      if (udp_sync_startup_done())
      {
        berps_epoch_plane_declare_demand(berps_nr_of_test_payload_packets());
        declared = true;
      }
    }
    sender_show_leds();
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
