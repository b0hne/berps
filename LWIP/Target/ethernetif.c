/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * File Name          : ethernetif.c
  * Description        : This file provides code for the configuration
  *                      of the ethernetif.c MiddleWare.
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
#include "lwip/opt.h"
#include "lwip/timeouts.h"
#include "netif/ethernet.h"
#include "netif/etharp.h"
#include "lwip/ethip6.h"
#include "ethernetif.h"
#include "lan8742.h"
#include <string.h>
#include "cmsis_os.h"
#include "lwip/tcpip.h"

/* Within 'USER CODE' section, code will be kept by default at each generation */
/* USER CODE BEGIN 0 */
#include "berps_protocol.h"
#include "udp_sync.h"
#include <stdio.h>
extern UART_HandleTypeDef huart2;

static const char *phy_link_str(int32_t s)
{
    switch (s)
    {
    case LAN8742_STATUS_100MBITS_FULLDUPLEX: return "100M-FULL";
    case LAN8742_STATUS_100MBITS_HALFDUPLEX: return "100M-HALF";
    case LAN8742_STATUS_10MBITS_FULLDUPLEX:  return "10M-FULL";
    case LAN8742_STATUS_10MBITS_HALFDUPLEX:  return "10M-HALF";
    case LAN8742_STATUS_AUTONEGO_NOTDONE:    return "AUTONEG";
    case LAN8742_STATUS_LINK_DOWN:           return "DOWN";
    default:                                 return "?(err)";
    }
}
static volatile uint8_t g_link_restart_req = 0;
void ethernetif_request_link_restart(void)
{
  g_link_restart_req = 1;
}

#define ETHIF_TX_BUSY_RETRIES (8U) /* ~8 x 5 ms; past that the ring is wedged */

/* USER CODE END 0 */

/* Private define ------------------------------------------------------------*/
/* The time to block waiting for input. */
#define TIME_WAITING_FOR_INPUT ( portMAX_DELAY )
/* Time to block waiting for transmissions to finish */
#define ETHIF_TX_TIMEOUT (5U)
/* USER CODE BEGIN OS_THREAD_STACK_SIZE_WITH_RTOS */
/* Stack size of the interface thread */
#define INTERFACE_THREAD_STACK_SIZE ( 350 )
/* USER CODE END OS_THREAD_STACK_SIZE_WITH_RTOS */
/* Network interface name */
#define IFNAME0 's'
#define IFNAME1 't'

/* ETH Setting  */
#define ETH_DMA_TRANSMIT_TIMEOUT               ( 20U )
#define ETH_TX_BUFFER_MAX             ((ETH_TX_DESC_CNT) * 2U)

/* USER CODE BEGIN 1 */

/* USER CODE END 1 */

/* Private variables ---------------------------------------------------------*/
/*
@Note: This interface is implemented to operate in zero-copy mode only:
        - Rx Buffers will be allocated from LwIP stack Rx memory pool,
          then passed to ETH HAL driver.
        - Tx Buffers will be allocated from LwIP stack memory heap,
          then passed to ETH HAL driver.

@Notes:
  1.a. ETH DMA Rx descriptors must be contiguous, the default count is 4,
       to customize it please redefine ETH_RX_DESC_CNT in ETH GUI (Rx Descriptor Length)
       so that updated value will be generated in stm32xxxx_hal_conf.h
  1.b. ETH DMA Tx descriptors must be contiguous, the default count is 4,
       to customize it please redefine ETH_TX_DESC_CNT in ETH GUI (Tx Descriptor Length)
       so that updated value will be generated in stm32xxxx_hal_conf.h

  2.a. Rx Buffers number must be between ETH_RX_DESC_CNT and 2*ETH_RX_DESC_CNT
  2.b. Rx Buffers must have the same size: ETH_RX_BUF_SIZE, this value must
       passed to ETH DMA in the init field (heth.Init.RxBuffLen)
  2.c  The RX Ruffers addresses and sizes must be properly defined to be aligned
       to L1-CACHE line size (32 bytes).
*/

/* Data Type Definitions */
typedef enum
{
  RX_ALLOC_OK       = 0x00,
  RX_ALLOC_ERROR    = 0x01
} RxAllocStatusTypeDef;

typedef struct
{
  struct pbuf_custom pbuf_custom;
  uint8_t buff[(ETH_RX_BUF_SIZE + 31) & ~31] __ALIGNED(32);
} RxBuff_t;

/* Memory Pool Declaration */
#define ETH_RX_BUFFER_CNT             16U
LWIP_MEMPOOL_DECLARE(RX_POOL, ETH_RX_BUFFER_CNT, sizeof(RxBuff_t), "Zero-copy RX PBUF pool");

/* Variable Definitions */
static uint8_t RxAllocStatus;

#if defined ( __ICCARM__ ) /*!< IAR Compiler */

#pragma location=0x2007c000
ETH_DMADescTypeDef  DMARxDscrTab[ETH_RX_DESC_CNT]; /* Ethernet Rx DMA Descriptors */
#pragma location=0x2007c0a0
ETH_DMADescTypeDef  DMATxDscrTab[ETH_TX_DESC_CNT]; /* Ethernet Tx DMA Descriptors */

#elif defined ( __CC_ARM )  /* MDK ARM Compiler */

__attribute__((at(0x2007c000))) ETH_DMADescTypeDef  DMARxDscrTab[ETH_RX_DESC_CNT]; /* Ethernet Rx DMA Descriptors */
__attribute__((at(0x2007c0a0))) ETH_DMADescTypeDef  DMATxDscrTab[ETH_TX_DESC_CNT]; /* Ethernet Tx DMA Descriptors */

#elif defined ( __GNUC__ ) /* GNU Compiler */

ETH_DMADescTypeDef DMARxDscrTab[ETH_RX_DESC_CNT] __attribute__((section(".RxDescripSection"))); /* Ethernet Rx DMA Descriptors */
ETH_DMADescTypeDef DMATxDscrTab[ETH_TX_DESC_CNT] __attribute__((section(".TxDescripSection")));   /* Ethernet Tx DMA Descriptors */

#endif

/* USER CODE BEGIN 2 */
#if BERPS_RX_ISR_STAMP
/* Arrival stamps taken in the ETH interrupt, one per RX descriptor (see
   BERPS_RX_ISR_STAMP in berps_protocol.h). Written by the handler, read by the
   EthIf thread in HAL_ETH_RxLinkCallback, cleared by the EthIf thread in
   HAL_ETH_RxAllocateCallback just before the descriptor goes back to the DMA.
   The handler preempts the thread and never the other way round, and every
   field is a single word, so no lock is needed. */
static volatile uint32_t s_rx_stamp_lo32[ETH_RX_DESC_CNT];
static volatile uint8_t s_rx_stamp_valid[ETH_RX_DESC_CNT];

/**
 * @brief Stamp every RX descriptor the DMA has completed and that has no stamp yet.
 *
 * Called first thing from ETH_IRQHandler with the TIM2 count read at its entry.
 * A descriptor holds a frame that is waiting to be read when the DMA has given
 * it back (OWN clear), it carries the last segment of a frame (LS set) and its
 * buffer is still attached (BackupAddr0 non-zero; the HAL clears that once the
 * frame has been read). HAL_ETH_RxAllocateCallback zeroes DESC0 before the HAL
 * re-arms a descriptor, so LS can only come from the DMA completing a new
 * frame: a descriptor that is being re-armed (buffer attached, OWN not yet
 * set) is never mistaken for a completed one. Frames completed within one
 * interrupt share one stamp. Four descriptors: a few dozen cycles per call.
 *
 * @param now_lo32 TIM2 count in microseconds (low 32 bits of the raw clock).
 */
void ethernetif_rx_stamp_isr(uint32_t now_lo32)
{
  for (uint32_t i = 0U; i < ETH_RX_DESC_CNT; i++)
  {
    const ETH_DMADescTypeDef *d = &DMARxDscrTab[i];
    if ((s_rx_stamp_valid[i] == 0U) && (d->BackupAddr0 != 0U) &&
        ((d->DESC0 & (ETH_DMARXDESC_OWN | ETH_DMARXDESC_LS)) == ETH_DMARXDESC_LS))
    {
      s_rx_stamp_lo32[i] = now_lo32;
      s_rx_stamp_valid[i] = 1U;
    }
  }
}
#else
/**
 * @brief Arrival stamping in the interrupt is compiled out (BERPS_RX_ISR_STAMP 0).
 *
 * @param now_lo32 unused.
 */
void ethernetif_rx_stamp_isr(uint32_t now_lo32)
{
  (void)now_lo32;
}
#endif
/* USER CODE END 2 */

osSemaphoreId RxPktSemaphore = NULL;   /* Semaphore to signal incoming packets */
osSemaphoreId TxPktSemaphore = NULL;   /* Semaphore to signal transmit packet complete */

/* Global Ethernet handle */
ETH_HandleTypeDef heth;
ETH_TxPacketConfig TxConfig;

/* Private function prototypes -----------------------------------------------*/
static void ethernetif_input(void const * argument);
static void RMII_Thread( void const * argument );
int32_t ETH_PHY_IO_Init(void);
int32_t ETH_PHY_IO_DeInit (void);
int32_t ETH_PHY_IO_ReadReg(uint32_t DevAddr, uint32_t RegAddr, uint32_t *pRegVal);
int32_t ETH_PHY_IO_WriteReg(uint32_t DevAddr, uint32_t RegAddr, uint32_t RegVal);
int32_t ETH_PHY_IO_GetTick(void);

lan8742_Object_t LAN8742;
lan8742_IOCtx_t  LAN8742_IOCtx = {ETH_PHY_IO_Init,
                                  ETH_PHY_IO_DeInit,
                                  ETH_PHY_IO_WriteReg,
                                  ETH_PHY_IO_ReadReg,
                                  ETH_PHY_IO_GetTick};

/* USER CODE BEGIN 3 */

/* USER CODE END 3 */

/* Private functions ---------------------------------------------------------*/
void pbuf_free_custom(struct pbuf *p);

/**
  * @brief  Ethernet Rx Transfer completed callback
  * @param  handlerEth: ETH handler
  * @retval None
  */
void HAL_ETH_RxCpltCallback(ETH_HandleTypeDef *handlerEth)
{
  osSemaphoreRelease(RxPktSemaphore);
}
/**
  * @brief  Ethernet Tx Transfer completed callback
  * @param  handlerEth: ETH handler
  * @retval None
  */
void HAL_ETH_TxCpltCallback(ETH_HandleTypeDef *handlerEth)
{
  osSemaphoreRelease(TxPktSemaphore);
}
/**
  * @brief  Ethernet DMA transfer error callback
  * @param  handlerEth: ETH handler
  * @retval None
  */
void HAL_ETH_ErrorCallback(ETH_HandleTypeDef *handlerEth)
{
  if((HAL_ETH_GetDMAError(handlerEth) & ETH_DMASR_RBUS) == ETH_DMASR_RBUS)
  {
     osSemaphoreRelease(RxPktSemaphore);
  }
}

/* USER CODE BEGIN 4 */

/* USER CODE END 4 */

/*******************************************************************************
                       LL Driver Interface ( LwIP stack --> ETH)
*******************************************************************************/
/**
 * @brief In this function, the hardware should be initialized.
 * Called from ethernetif_init().
 *
 * @param netif the already initialized lwip network interface structure
 *        for this ethernetif
 */
static void low_level_init(struct netif *netif)
{
  HAL_StatusTypeDef hal_eth_init_status = HAL_OK;
  uint32_t duplex, speed = 0;
  int32_t PHYLinkState = 0;
  ETH_MACConfigTypeDef MACConf = {0};
  /* Start ETH HAL Init */

   uint8_t MACAddr[6] ;
  heth.Instance = ETH;
  MACAddr[0] = 0x00;
  MACAddr[1] = 0x80;
  MACAddr[2] = 0xE1;
  MACAddr[3] = 0x00;
  MACAddr[4] = 0x00;
  MACAddr[5] = 0x00;
  heth.Init.MACAddr = &MACAddr[0];
  heth.Init.MediaInterface = HAL_ETH_RMII_MODE;
  heth.Init.TxDesc = DMATxDscrTab;
  heth.Init.RxDesc = DMARxDscrTab;
  heth.Init.RxBuffLen = 1536;

  /* USER CODE BEGIN MACADDRESS */
  /* One firmware runs on every board, so the generated MAC
     (00:80:E1:00:00:00) is identical across all of them. A duplicate MAC
     makes the switch forward unicast to only one board at a time, so clock-
     sync replies reach whichever board transmitted last and the rest time
     out (broadcasts still work, which is why the status log always arrives).
     Derive a unique, locally-administered MAC from the per-board identity. */
  {
    uint8_t ip[4];
    uint32_t k = berps_uid_key();   /* FNV hash of the 96-bit UID */
    berps_get_ip(ip);               /* host octet from the UID table */
    MACAddr[0] = 0x02;              /* locally administered, unicast */
    MACAddr[1] = (uint8_t)(k >> 24);
    MACAddr[2] = (uint8_t)(k >> 16);
    MACAddr[3] = (uint8_t)(k >> 8);
    MACAddr[4] = (uint8_t)(k);
    MACAddr[5] = ip[3];            /* host octet: readable board id in captures */
  }
  /* USER CODE END MACADDRESS */

  hal_eth_init_status = HAL_ETH_Init(&heth);

  memset(&TxConfig, 0 , sizeof(ETH_TxPacketConfig));
  TxConfig.Attributes = ETH_TX_PACKETS_FEATURES_CSUM | ETH_TX_PACKETS_FEATURES_CRCPAD;
  TxConfig.ChecksumCtrl = ETH_CHECKSUM_IPHDR_PAYLOAD_INSERT_PHDR_CALC;
  TxConfig.CRCPadCtrl = ETH_CRC_PAD_INSERT;

  /* End ETH HAL Init */

  /* Initialize the RX POOL */
  LWIP_MEMPOOL_INIT(RX_POOL);

#if LWIP_ARP || LWIP_ETHERNET

  /* set MAC hardware address length */
  netif->hwaddr_len = ETH_HWADDR_LEN;

  /* set MAC hardware address */
  netif->hwaddr[0] =  heth.Init.MACAddr[0];
  netif->hwaddr[1] =  heth.Init.MACAddr[1];
  netif->hwaddr[2] =  heth.Init.MACAddr[2];
  netif->hwaddr[3] =  heth.Init.MACAddr[3];
  netif->hwaddr[4] =  heth.Init.MACAddr[4];
  netif->hwaddr[5] =  heth.Init.MACAddr[5];

  /* maximum transfer unit */
  netif->mtu = ETH_MAX_PAYLOAD;

  /* Accept broadcast address and ARP traffic */
  /* don't set NETIF_FLAG_ETHARP if this device is not an ethernet one */
  #if LWIP_ARP
    netif->flags |= NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP;
  #else
    netif->flags |= NETIF_FLAG_BROADCAST;
  #endif /* LWIP_ARP */

  /* create a binary semaphore used for informing ethernetif of frame reception */
  osSemaphoreDef(RxSem);
  RxPktSemaphore = osSemaphoreCreate(osSemaphore(RxSem), 1);

  /* create a binary semaphore used for informing ethernetif of frame transmission */
  osSemaphoreDef(TxSem);
  TxPktSemaphore = osSemaphoreCreate(osSemaphore(TxSem), 1);

  /* Decrease the semaphore's initial count from 1 to 0 */
  osSemaphoreWait(RxPktSemaphore, 0);
  osSemaphoreWait(TxPktSemaphore, 0);

  /* create the task that handles the ETH_MAC */
/* USER CODE BEGIN OS_THREAD_DEF_CREATE_CMSIS_RTOS_V1 */
  osThreadDef(EthIf, ethernetif_input, osPriorityNormal, 0, INTERFACE_THREAD_STACK_SIZE);

  osThreadCreate (osThread(EthIf), netif);
/* USER CODE END OS_THREAD_DEF_CREATE_CMSIS_RTOS_V1 */

/* USER CODE BEGIN PHY_PRE_CONFIG */
#if BERPS_HELLO != 2 /* stage 2 of the 216 MHz bisect: leave the PHY on its straps */
  /* MDIO clock FIRST. The divider is otherwise configured only later, in
     ETH_PHY_IO_Init (called from LAN8742_Init), so the two register writes
     below went out on the reset divider, HCLK/42: 2.29 MHz at 96 MHz, in spec
     by luck, but 5.14 MHz at 216 MHz, twice the LAN8742's 2.5 MHz limit.
     Found 2026-09-20 while chasing the dark boards at 216 MHz. It was not
     their cause (that was the daisy-chained 5 V feed), but it is out of spec
     at any core clock above 105 MHz. */
  HAL_ETH_SetMDIOClockRange(&heth);
  /* Give the PHY time to wake up before the first management access. After
     nRST (tied to the MCU's NRST through SB177) the LAN8742 has to start its
     25 MHz crystal and lock its PLL; start-up time varies from unit to unit.
     At 96 MHz the boot code reached this point late enough by luck; at
     216 MHz it arrives more than twice as early, and nothing guaranteed that
     the two writes below found a PHY that listens. HAL_Delay is tick-based,
     so this wait does not shrink with the core clock. */
  HAL_Delay(100);
  /* A clean PHY reset of our own. The board ties the PHY's nRST to the MCU's
     NRST (SB177), and a software/system reset pulses that line for ~20 us,
     under the LAN8742's 100 us minimum, so after a flash or a debugger reset
     the PHY may be only half reset. Soft-reset it through BCR bit 15, wait for
     the bit to clear, then let it settle before it is configured. */
  {
    uint32_t bcr_rst = 0U;
    uint32_t t_rst = HAL_GetTick();
    HAL_ETH_WritePHYRegister(&heth, 0, 0, 0x8000U);
    do
    {
      HAL_Delay(2);
      if (HAL_ETH_ReadPHYRegister(&heth, 0, 0, &bcr_rst) != HAL_OK)
      {
        bcr_rst = 0x8000U;
      }
    } while (((bcr_rst & 0x8000U) != 0U) && ((HAL_GetTick() - t_rst) < 500U));
    HAL_Delay(50);
  }
  /* Regen-checklist item — this block was lost in the e21 CubeMX regen and
     its absence set up the e39 hard fault. Advertise 100M full-duplex ONLY:
     the LAN8742's default advertisement occasionally settles 10M/half under
     cold boot or link disturbance, which mismatches the switch (RX-dead,
     48492de) or wedges TX under load (e39). Restricted, the link can only
     agree on 100full or stay down. */
  HAL_ETH_WritePHYRegister(&heth, 0, 4, 0x0101); /* ANAR: 100BASE-TX FD only */
  HAL_ETH_WritePHYRegister(&heth, 0, 0, 0x1200); /* BCR: autoneg en + restart */
  HAL_Delay(200);                                /* let the restart settle */
#endif /* BERPS_HELLO != 2 */
/* USER CODE END PHY_PRE_CONFIG */

  /* Set PHY IO functions */
  LAN8742_RegisterBusIO(&LAN8742, &LAN8742_IOCtx);

  /* Initialize the LAN8742 ETH PHY */
  if(LAN8742_Init(&LAN8742) != LAN8742_STATUS_OK)
  {
    netif_set_link_down(netif);
    netif_set_down(netif);
    return;
  }

  if (hal_eth_init_status == HAL_OK)
  {
    PHYLinkState = LAN8742_GetLinkState(&LAN8742);

    /* Get link state */
    if(PHYLinkState <= LAN8742_STATUS_LINK_DOWN)
    {
      netif_set_link_down(netif);
      netif_set_down(netif);
    }
    else
    {
      switch (PHYLinkState)
      {
      case LAN8742_STATUS_100MBITS_FULLDUPLEX:
        duplex = ETH_FULLDUPLEX_MODE;
        speed = ETH_SPEED_100M;
        break;
      case LAN8742_STATUS_100MBITS_HALFDUPLEX:
        duplex = ETH_HALFDUPLEX_MODE;
        speed = ETH_SPEED_100M;
        break;
      case LAN8742_STATUS_10MBITS_FULLDUPLEX:
        duplex = ETH_FULLDUPLEX_MODE;
        speed = ETH_SPEED_10M;
        break;
      case LAN8742_STATUS_10MBITS_HALFDUPLEX:
        duplex = ETH_HALFDUPLEX_MODE;
        speed = ETH_SPEED_10M;
        break;
      default:
        duplex = ETH_FULLDUPLEX_MODE;
        speed = ETH_SPEED_100M;
        break;
      }

    /* Get MAC Config MAC */
    HAL_ETH_GetMACConfig(&heth, &MACConf);
    MACConf.DuplexMode = duplex;
    MACConf.Speed = speed;
    HAL_ETH_SetMACConfig(&heth, &MACConf);

    HAL_ETH_Start_IT(&heth);
    netif_set_up(netif);
    netif_set_link_up(netif);

/* USER CODE BEGIN PHY_POST_CONFIG */
    {
      char b[64];
      int n = snprintf(b, sizeof(b), "boot link: %s (state=%ld)\r\n",
                       phy_link_str(PHYLinkState), (long)PHYLinkState);
      if (n > 0) { berps_uart_write((uint8_t *)b, n); }
    }

/* USER CODE END PHY_POST_CONFIG */
    }

  }
  else
  {
    Error_Handler();
  }
#endif /* LWIP_ARP || LWIP_ETHERNET */

/* USER CODE BEGIN LOW_LEVEL_INIT */

/* USER CODE END LOW_LEVEL_INIT */

  if(HAL_GetREVID() == 0x1000)
  {
    /*
      This thread will keep resetting the RMII interface until good frames are received
    */
    osThreadDef(RMII_Watchdog, RMII_Thread, osPriorityRealtime, 0, configMINIMAL_STACK_SIZE);
    osThreadCreate (osThread(RMII_Watchdog), NULL);
  }
}

/**
 * @brief This function should do the actual transmission of the packet. The packet is
 * contained in the pbuf that is passed to the function. This pbuf
 * might be chained.
 *
 * @param netif the lwip network interface structure for this ethernetif
 * @param p the MAC packet to send (e.g. IP packet including MAC addresses and type)
 * @return ERR_OK if the packet could be sent
 *         an err_t value if the packet couldn't be sent
 *
 * @note Returning ERR_MEM here if a DMA queue of your MAC is full can lead to
 *       strange results. You might consider waiting for space in the DMA queue
 *       to become available since the stack doesn't retry to send a packet
 *       dropped because of memory failure (except for the TCP timers).
 */

static err_t low_level_output(struct netif *netif, struct pbuf *p)
{
  uint32_t i = 0U;
  struct pbuf *q = NULL;
  err_t errval = ERR_OK;
  ETH_BufferTypeDef Txbuffer[ETH_TX_DESC_CNT] = {0};

  memset(Txbuffer, 0 , ETH_TX_DESC_CNT*sizeof(ETH_BufferTypeDef));

  for(q = p; q != NULL; q = q->next)
  {
    if(i >= ETH_TX_DESC_CNT)
      return ERR_IF;

    Txbuffer[i].buffer = q->payload;
    Txbuffer[i].len = q->len;

    if(i>0)
    {
      Txbuffer[i-1].next = &Txbuffer[i];
    }

    if(q->next == NULL)
    {
      Txbuffer[i].next = NULL;
    }

    i++;
  }

  TxConfig.Length = p->tot_len;
  TxConfig.TxBuffer = Txbuffer;
  TxConfig.pData = p;

  pbuf_ref(p);

  uint32_t busy_tries = 0U;

  do
  {
    if(HAL_ETH_Transmit_IT(&heth, &TxConfig) == HAL_OK)
    {
      errval = ERR_OK;
      HAL_ETH_ReleaseTxPacket(&heth);
    }
    else
    {
      if(HAL_ETH_GetError(&heth) & HAL_ETH_ERROR_BUSY)
      {
        busy_tries++;
        if(busy_tries > ETHIF_TX_BUSY_RETRIES)
        {
          /* The ring has not drained for ~40 ms: the link is gone or the MAC
             is mid-reconfiguration. Deadlines are firm — a frame this late is
             worthless — so drop it instead of parking this task (and the lwIP
             core lock) here forever; a parked sender resuming into restarted
             MAC state is how e39 hard-faulted. */
          pbuf_free(p);
          errval = ERR_IF;
        }
        else
        {
          /* Wait for descriptors to become available */
          osSemaphoreWait(TxPktSemaphore, ETHIF_TX_TIMEOUT);
          HAL_ETH_ReleaseTxPacket(&heth);
          errval = ERR_BUF;
        }
      }
      else
      {
        /* Other error */
        pbuf_free(p);
        errval = ERR_IF;
      }
    }
  }while(errval == ERR_BUF);

  return errval;
}

/**
 * @brief Should allocate a pbuf and transfer the bytes of the incoming
 * packet from the interface into the pbuf.
 *
 * @param netif the lwip network interface structure for this ethernetif
 * @return a pbuf filled with the received packet (including MAC header)
 *         NULL on memory error
   */
static struct pbuf * low_level_input(struct netif *netif)
{
  struct pbuf *p = NULL;

  if(RxAllocStatus == RX_ALLOC_OK)
  {
    HAL_ETH_ReadData(&heth, (void **)&p);
  }

  return p;
}

/**
 * @brief This function should be called when a packet is ready to be read
 * from the interface. It uses the function low_level_input() that
 * should handle the actual reception of bytes from the network
 * interface. Then the type of the received packet is determined and
 * the appropriate input function is called.
 *
 * @param netif the lwip network interface structure for this ethernetif
 */
static void ethernetif_input(void const * argument)
{
  struct pbuf *p = NULL;
  struct netif *netif = (struct netif *) argument;

  for( ;; )
  {
    if (osSemaphoreWait(RxPktSemaphore, TIME_WAITING_FOR_INPUT) == osOK)
    {
      do
      {
        p = low_level_input( netif );
        if (p != NULL)
        {
          if (netif->input( p, netif) != ERR_OK )
          {
            pbuf_free(p);
          }
        }
      } while(p!=NULL);
    }
  }
}

#if !LWIP_ARP
/**
 * This function has to be completed by user in case of ARP OFF.
 *
 * @param netif the lwip network interface structure for this ethernetif
 * @return ERR_OK if ...
 */
static err_t low_level_output_arp_off(struct netif *netif, struct pbuf *q, const ip4_addr_t *ipaddr)
{
  err_t errval;
  errval = ERR_OK;

/* USER CODE BEGIN 5 */

/* USER CODE END 5 */

  return errval;

}
#endif /* LWIP_ARP */

/**
 * @brief Should be called at the beginning of the program to set up the
 * network interface. It calls the function low_level_init() to do the
 * actual setup of the hardware.
 *
 * This function should be passed as a parameter to netif_add().
 *
 * @param netif the lwip network interface structure for this ethernetif
 * @return ERR_OK if the loopif is initialized
 *         ERR_MEM if private data couldn't be allocated
 *         any other err_t on error
 */
err_t ethernetif_init(struct netif *netif)
{
  LWIP_ASSERT("netif != NULL", (netif != NULL));

#if LWIP_NETIF_HOSTNAME
  /* Initialize interface hostname */
  netif->hostname = "lwip";
#endif /* LWIP_NETIF_HOSTNAME */

  /*
   * Initialize the snmp variables and counters inside the struct netif.
   * The last argument should be replaced with your link speed, in units
   * of bits per second.
   */
  // MIB2_INIT_NETIF(netif, snmp_ifType_ethernet_csmacd, LINK_SPEED_OF_YOUR_NETIF_IN_BPS);

  netif->name[0] = IFNAME0;
  netif->name[1] = IFNAME1;
  /* We directly use etharp_output() here to save a function call.
   * You can instead declare your own function an call etharp_output()
   * from it if you have to do some checks before sending (e.g. if link
   * is available...) */

#if LWIP_IPV4
#if LWIP_ARP || LWIP_ETHERNET
#if LWIP_ARP
  netif->output = etharp_output;
#else
  /* The user should write its own code in low_level_output_arp_off function */
  netif->output = low_level_output_arp_off;
#endif /* LWIP_ARP */
#endif /* LWIP_ARP || LWIP_ETHERNET */
#endif /* LWIP_IPV4 */

#if LWIP_IPV6
  netif->output_ip6 = ethip6_output;
#endif /* LWIP_IPV6 */

  netif->linkoutput = low_level_output;

  /* initialize the hardware */
  low_level_init(netif);

  return ERR_OK;
}

/**
  * @brief  Custom Rx pbuf free callback
  * @param  pbuf: pbuf to be freed
  * @retval None
  */
void pbuf_free_custom(struct pbuf *p)
{
  struct pbuf_custom* custom_pbuf = (struct pbuf_custom*)p;
  LWIP_MEMPOOL_FREE(RX_POOL, custom_pbuf);

  /* If the Rx Buffer Pool was exhausted, signal the ethernetif_input task to
   * call HAL_ETH_GetRxDataBuffer to rebuild the Rx descriptors. */

  if (RxAllocStatus == RX_ALLOC_ERROR)
  {
    RxAllocStatus = RX_ALLOC_OK;
    osSemaphoreRelease(RxPktSemaphore);
  }
}

/* USER CODE BEGIN 6 */

/**
* @brief  Returns the current time in milliseconds
*         when LWIP_TIMERS == 1 and NO_SYS == 1
* @param  None
* @retval Current Time value
*/
u32_t sys_now(void)
{
  return HAL_GetTick();
}

/* USER CODE END 6 */

/**
  * @brief  Initializes the ETH MSP.
  * @param  ethHandle: ETH handle
  * @retval None
  */

void HAL_ETH_MspInit(ETH_HandleTypeDef* ethHandle)
{
  GPIO_InitTypeDef GPIO_InitStruct = {0};
  if(ethHandle->Instance==ETH)
  {
  /* USER CODE BEGIN ETH_MspInit 0 */

  /* USER CODE END ETH_MspInit 0 */
    /* Enable Peripheral clock */
    __HAL_RCC_ETH_CLK_ENABLE();

    __HAL_RCC_GPIOC_CLK_ENABLE();
    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_GPIOB_CLK_ENABLE();
    __HAL_RCC_GPIOG_CLK_ENABLE();
    /**ETH GPIO Configuration
    PC1     ------> ETH_MDC
    PA1     ------> ETH_REF_CLK
    PA2     ------> ETH_MDIO
    PA7     ------> ETH_CRS_DV
    PC4     ------> ETH_RXD0
    PC5     ------> ETH_RXD1
    PB13     ------> ETH_TXD1
    PG11     ------> ETH_TX_EN
    PG13     ------> ETH_TXD0
    */
    GPIO_InitStruct.Pin = RMII_MDC_Pin|RMII_RXD0_Pin|RMII_RXD1_Pin;
    GPIO_InitStruct.Mode = GPIO_MODE_AF_PP;
    GPIO_InitStruct.Pull = GPIO_NOPULL;
    GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_HIGH;
    GPIO_InitStruct.Alternate = GPIO_AF11_ETH;
    HAL_GPIO_Init(GPIOC, &GPIO_InitStruct);

    GPIO_InitStruct.Pin = RMII_REF_CLK_Pin|RMII_MDIO_Pin|RMII_CRS_DV_Pin;
    GPIO_InitStruct.Mode = GPIO_MODE_AF_PP;
    GPIO_InitStruct.Pull = GPIO_NOPULL;
    GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_HIGH;
    GPIO_InitStruct.Alternate = GPIO_AF11_ETH;
    HAL_GPIO_Init(GPIOA, &GPIO_InitStruct);

    GPIO_InitStruct.Pin = RMII_TXD1_Pin;
    GPIO_InitStruct.Mode = GPIO_MODE_AF_PP;
    GPIO_InitStruct.Pull = GPIO_NOPULL;
    GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_HIGH;
    GPIO_InitStruct.Alternate = GPIO_AF11_ETH;
    HAL_GPIO_Init(RMII_TXD1_GPIO_Port, &GPIO_InitStruct);

    GPIO_InitStruct.Pin = RMII_TX_EN_Pin|RMII_TXD0_Pin;
    GPIO_InitStruct.Mode = GPIO_MODE_AF_PP;
    GPIO_InitStruct.Pull = GPIO_NOPULL;
    GPIO_InitStruct.Speed = GPIO_SPEED_FREQ_HIGH;
    GPIO_InitStruct.Alternate = GPIO_AF11_ETH;
    HAL_GPIO_Init(GPIOG, &GPIO_InitStruct);

    /* Peripheral interrupt init */
    HAL_NVIC_SetPriority(ETH_IRQn, 6, 0);
    HAL_NVIC_EnableIRQ(ETH_IRQn);
  /* USER CODE BEGIN ETH_MspInit 1 */
    /* One level below TIM2: see BERPS_IRQ_PRIO_IO in berps_protocol.h. Set here
       as well as in berps.ioc, so that a regeneration cannot move it. */
    _Static_assert((BERPS_IRQ_PRIO_IO >= configLIBRARY_MAX_SYSCALL_INTERRUPT_PRIORITY) &&
                       (BERPS_IRQ_PRIO_IO < configLIBRARY_LOWEST_INTERRUPT_PRIORITY),
                   "the ETH and UART handlers call the RTOS and must stay above the kernel");
    HAL_NVIC_SetPriority(ETH_IRQn, BERPS_IRQ_PRIO_IO, 0);
  /* USER CODE END ETH_MspInit 1 */
  }
}

void HAL_ETH_MspDeInit(ETH_HandleTypeDef* ethHandle)
{
  if(ethHandle->Instance==ETH)
  {
  /* USER CODE BEGIN ETH_MspDeInit 0 */

  /* USER CODE END ETH_MspDeInit 0 */
    /* Peripheral clock disable */
    __HAL_RCC_ETH_CLK_DISABLE();

    /**ETH GPIO Configuration
    PC1     ------> ETH_MDC
    PA1     ------> ETH_REF_CLK
    PA2     ------> ETH_MDIO
    PA7     ------> ETH_CRS_DV
    PC4     ------> ETH_RXD0
    PC5     ------> ETH_RXD1
    PB13     ------> ETH_TXD1
    PG11     ------> ETH_TX_EN
    PG13     ------> ETH_TXD0
    */
    HAL_GPIO_DeInit(GPIOC, RMII_MDC_Pin|RMII_RXD0_Pin|RMII_RXD1_Pin);

    HAL_GPIO_DeInit(GPIOA, RMII_REF_CLK_Pin|RMII_MDIO_Pin|RMII_CRS_DV_Pin);

    HAL_GPIO_DeInit(RMII_TXD1_GPIO_Port, RMII_TXD1_Pin);

    HAL_GPIO_DeInit(GPIOG, RMII_TX_EN_Pin|RMII_TXD0_Pin);

    /* Peripheral interrupt Deinit*/
    HAL_NVIC_DisableIRQ(ETH_IRQn);

  /* USER CODE BEGIN ETH_MspDeInit 1 */

  /* USER CODE END ETH_MspDeInit 1 */
  }
}

/*******************************************************************************
                       PHI IO Functions
*******************************************************************************/
/**
  * @brief  Initializes the MDIO interface GPIO and clocks.
  * @param  None
  * @retval 0 if OK, -1 if ERROR
  */
int32_t ETH_PHY_IO_Init(void)
{
  /* We assume that MDIO GPIO configuration is already done
     in the ETH_MspInit() else it should be done here
  */

  /* Configure the MDIO Clock */
  HAL_ETH_SetMDIOClockRange(&heth);

  return 0;
}

/**
  * @brief  De-Initializes the MDIO interface .
  * @param  None
  * @retval 0 if OK, -1 if ERROR
  */
int32_t ETH_PHY_IO_DeInit (void)
{
  return 0;
}

/**
  * @brief  Read a PHY register through the MDIO interface.
  * @param  DevAddr: PHY port address
  * @param  RegAddr: PHY register address
  * @param  pRegVal: pointer to hold the register value
  * @retval 0 if OK -1 if Error
  */
int32_t ETH_PHY_IO_ReadReg(uint32_t DevAddr, uint32_t RegAddr, uint32_t *pRegVal)
{
  if(HAL_ETH_ReadPHYRegister(&heth, DevAddr, RegAddr, pRegVal) != HAL_OK)
  {
    return -1;
  }

  return 0;
}

/**
  * @brief  Write a value to a PHY register through the MDIO interface.
  * @param  DevAddr: PHY port address
  * @param  RegAddr: PHY register address
  * @param  RegVal: Value to be written
  * @retval 0 if OK -1 if Error
  */
int32_t ETH_PHY_IO_WriteReg(uint32_t DevAddr, uint32_t RegAddr, uint32_t RegVal)
{
  if(HAL_ETH_WritePHYRegister(&heth, DevAddr, RegAddr, RegVal) != HAL_OK)
  {
    return -1;
  }

  return 0;
}

/**
  * @brief  Get the time in millisecons used for internal PHY driver process.
  * @retval Time value
  */
int32_t ETH_PHY_IO_GetTick(void)
{
  return HAL_GetTick();
}

/**
  * @brief  Check the ETH link state then update ETH driver and netif link accordingly.
  * @retval None
  */

void ethernet_link_thread(void const * argument)
{
  ETH_MACConfigTypeDef MACConf = {0};
  int32_t PHYLinkState = 0;

  struct netif *netif = (struct netif *) argument;
/* USER CODE BEGIN ETH link init */
  osDelay(2000);   /* let the PHY power up and autoneg fully settle before the
                      first link evaluation, so a transient negotiation isn't
                      latched */
/* USER CODE END ETH link init */

  for(;;)
  {
  PHYLinkState = LAN8742_GetLinkState(&LAN8742);

  /* Serialize every MAC/netif transition against in-flight senders: a socket
     sender holds the lwIP core lock across low_level_output (core locking is
     on), so taking it here excludes both e39 fault ingredients — Stop/Start
     racing a parked HAL_ETH_Transmit_IT, and netif_set_up's gratuitous ARP
     interleaving on the shared TxConfig from this thread's context.
     Only a clean 100M-FULL negotiation is usable; anything else while up
     (a disturbed renegotiation to 10M/half) is treated as link loss rather
     than reconfiguring the MAC into a ~30x oversubscribed mode. */
  if(netif_is_link_up(netif) && (PHYLinkState != LAN8742_STATUS_100MBITS_FULLDUPLEX))
  {
    LOCK_TCPIP_CORE();
    HAL_ETH_Stop_IT(&heth);
    netif_set_down(netif);
    netif_set_link_down(netif);
    UNLOCK_TCPIP_CORE();
  }
  else if(!netif_is_link_up(netif) && (PHYLinkState == LAN8742_STATUS_100MBITS_FULLDUPLEX))
  {
    HAL_ETH_GetMACConfig(&heth, &MACConf);
    MACConf.DuplexMode = ETH_FULLDUPLEX_MODE;
    MACConf.Speed = ETH_SPEED_100M;
    LOCK_TCPIP_CORE();
    HAL_ETH_SetMACConfig(&heth, &MACConf);
    HAL_ETH_Start_IT(&heth);
    netif_set_up(netif);   /* gratuitous ARP now goes out under the lock */
    netif_set_link_up(netif);
    UNLOCK_TCPIP_CORE();
  }

/* USER CODE BEGIN ETH link Thread core code for User BSP */
  {
    static int32_t last_phy = -100;
    if (PHYLinkState != last_phy)
    {
      last_phy = PHYLinkState;
      char b[72];
      int n = snprintf(b, sizeof(b), "link: %s (state=%ld) netif_up=%d\r\n",
                       phy_link_str(PHYLinkState), (long)PHYLinkState,
                       (int)netif_is_link_up(netif));
      if (n > 0) { berps_uart_write((uint8_t *)b, n); }
    }
  }
    /* Autoneg rescue: a disturbed partner can leave the PHY parked in a mode
       we refuse (parallel-detect 10M-half). Since e40 never brings the netif
       up in that state, and the boot-order watchdog in berps_task cannot fire
       once the link is down, nothing would restart negotiation and the node
       would stay dark until a power cycle. Retry every ~5 s, which is long
       enough for a restarted negotiation to complete undisturbed. */
    {
      static uint32_t bad_polls = 0U;
      /* Rescue ONLY a parked PHY: negotiation COMPLETED on a mode we refuse.
         LINK_DOWN and AUTONEGO_NOTDONE mean the PHY is still working on it,
         and it retries by itself; counting those as bad made this block
         restart negotiation every 5 s into attempts still in flight. With
         this and the PHY_PRE_CONFIG changes the fleet links 11/11 within
         10 s of a reset (2026-09-20, measured at 96 MHz). */
      const bool parked = (PHYLinkState == LAN8742_STATUS_100MBITS_HALFDUPLEX) ||
                          (PHYLinkState == LAN8742_STATUS_10MBITS_FULLDUPLEX) ||
                          (PHYLinkState == LAN8742_STATUS_10MBITS_HALFDUPLEX);
#if BERPS_HELLO == 2 || BERPS_HELLO == 3 /* bisect stages: rescue off */
      if (0 && parked)
#else
      if (parked)
#endif
      {
        bad_polls++;
        if (bad_polls >= 50U) /* 50 x 100 ms poll */
        {
          bad_polls = 0U;
          g_link_restart_req = 1;
        }
      }
      else
      {
        bad_polls = 0U;
      }
    }
    if (g_link_restart_req)
  {
    g_link_restart_req = 0;
    uint32_t bcr = 0;
    if (HAL_ETH_ReadPHYRegister(&heth, LAN8742.DevAddr, LAN8742_BCR, &bcr) == HAL_OK)
    {
      bcr |= (LAN8742_BCR_AUTONEGO_EN | LAN8742_BCR_RESTART_AUTONEGO);
      HAL_ETH_WritePHYRegister(&heth, LAN8742.DevAddr, LAN8742_BCR, bcr);
    }
  }


/* USER CODE END ETH link Thread core code for User BSP */

    osDelay(100);
  }
}

void HAL_ETH_RxAllocateCallback(uint8_t **buff)
{
/* USER CODE BEGIN HAL ETH RxAllocateCallback */
#if BERPS_RX_ISR_STAMP
  /* The HAL calls this for a descriptor whose frame has been read (buffer
     detached), right before it attaches the new buffer and hands the descriptor
     back to the DMA. Drop the old stamp and the old status word now: from here
     on LS in DESC0 can only mean that the DMA has completed a NEW frame, which
     is what ethernetif_rx_stamp_isr() keys on. DESC0 first, so an interrupt
     between the two writes sees no LS and stamps nothing. */
  for (uint32_t i = 0U; i < ETH_RX_DESC_CNT; i++)
  {
    if (DMARxDscrTab[i].BackupAddr0 == 0U)
    {
      DMARxDscrTab[i].DESC0 = 0U;
      s_rx_stamp_valid[i] = 0U;
    }
  }
#endif
  struct pbuf_custom *p = LWIP_MEMPOOL_ALLOC(RX_POOL);
  if (p)
  {
    /* Get the buff from the struct pbuf address. */
    *buff = (uint8_t *)p + offsetof(RxBuff_t, buff);
    p->custom_free_function = pbuf_free_custom;
    /* Initialize the struct pbuf.
    * This must be performed whenever a buffer's allocated because it may be
    * changed by lwIP or the app, e.g., pbuf_free decrements ref. */
    pbuf_alloced_custom(PBUF_RAW, 0, PBUF_REF, p, *buff, ETH_RX_BUF_SIZE);
  }
  else
  {
    RxAllocStatus = RX_ALLOC_ERROR;
    *buff = NULL;
  }
/* USER CODE END HAL ETH RxAllocateCallback */
}

void HAL_ETH_RxLinkCallback(void **pStart, void **pEnd, uint8_t *buff, uint16_t Length)
{
/* USER CODE BEGIN HAL ETH RxLinkCallback */

  struct pbuf **ppStart = (struct pbuf **)pStart;
  struct pbuf **ppEnd = (struct pbuf **)pEnd;
  struct pbuf *p = NULL;

  /* Get the struct pbuf from the buff address. */
  p = (struct pbuf *)(buff - offsetof(RxBuff_t, buff));
  p->next = NULL;
  p->tot_len = 0;
  p->len = Length;
#if BERPS_RX_ISR_STAMP
  {
    /* The descriptor being read is the one this buffer is still attached to. */
    uint32_t stamp_lo32 = 0U;
    bool have_stamp = false;
    for (uint32_t i = 0U; i < ETH_RX_DESC_CNT; i++)
    {
      if (DMARxDscrTab[i].BackupAddr0 == (uint32_t)buff)
      {
        if (s_rx_stamp_valid[i] != 0U)
        {
          stamp_lo32 = s_rx_stamp_lo32[i];
          have_stamp = true;
        }
        break;
      }
    }
    udp_sync_rx_arrival_hook(buff, Length, have_stamp ? &stamp_lo32 : NULL);
  }
#else
  udp_sync_rx_arrival_hook(buff, Length, NULL); /* t4 stamp: earliest same-thread point */
#endif


  /* Chain the buffer. */
  if (!*ppStart)
  {
    /* The first buffer of the packet. */
    *ppStart = p;
  }
  else
  {
    /* Chain the buffer to the end of the packet. */
    (*ppEnd)->next = p;
  }
  *ppEnd  = p;

  /* Update the total length of all the buffers of the chain. Each pbuf in the chain should have its tot_len
   * set to its own length, plus the length of all the following pbufs in the chain. */
  for (p = *ppStart; p != NULL; p = p->next)
  {
    p->tot_len += Length;
  }

  /* Invalidate data cache because Rx DMA's writing to physical memory makes it stale. */
  SCB_InvalidateDCache_by_Addr((uint32_t *)buff, Length);

/* USER CODE END HAL ETH RxLinkCallback */
}

void HAL_ETH_TxFreeCallback(uint32_t * buff)
{
/* USER CODE BEGIN HAL ETH TxFreeCallback */

  pbuf_free((struct pbuf *)buff);

/* USER CODE END HAL ETH TxFreeCallback */
}

/* USER CODE BEGIN 8 */

/* USER CODE END 8 */

void RMII_Thread( void const * argument )
{
  (void) argument;

  for(;;)
  {
    /* some unicast good packets are received */
    if(heth.Instance->MMCRGUFCR > 0U)
    {
      /* RMII Init is OK: Delete the Thread */
      osThreadTerminate(NULL);
    }
    else if(heth.Instance->MMCRFCECR > 10U)
    {
      /* ETH received too many packets with CRC errors, resetting RMII */
      SYSCFG->PMC &= ~SYSCFG_PMC_MII_RMII_SEL;
      SYSCFG->PMC |= SYSCFG_PMC_MII_RMII_SEL;

      heth.Instance->MMCCR |= ETH_MMCCR_CR;
    }
    else
    {
      /* Delay 200 ms */
      osDelay(200);
    }
  }
}
