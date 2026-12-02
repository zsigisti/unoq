/* SD Host Controller (SDHCI 2.00-4.x) registers used by sdhc.c. */
#ifndef _DEV_SDMMC_SDHCREG_H_
#define _DEV_SDMMC_SDHCREG_H_

#define SDHC_BLOCK_SIZE		0x04
#define SDHC_BLOCK_COUNT	0x06
#define SDHC_ARGUMENT		0x08
#define SDHC_TRANSFER_MODE	0x0c
#define  TM_DMA_EN		(1 << 0)
#define  TM_BLK_CNT_EN		(1 << 1)
#define  TM_AUTO_CMD12		(1 << 2)
#define  TM_READ		(1 << 4)
#define  TM_MULTI		(1 << 5)
#define SDHC_COMMAND		0x0e
#define  CMD_RESP_NONE		0x00
#define  CMD_RESP_136		0x01
#define  CMD_RESP_48		0x02
#define  CMD_RESP_48_BUSY	0x03
#define  CMD_CRC		(1 << 3)
#define  CMD_INDEX		(1 << 4)
#define  CMD_DATA		(1 << 5)
#define SDHC_RESPONSE		0x10	/* 4 x 32 bits */
#define SDHC_DATA		0x20
#define SDHC_PRESENT_STATE	0x24
#define  PS_CMD_INHIBIT		(1 << 0)
#define  PS_DAT_INHIBIT		(1 << 1)
#define  PS_DAT0		(1 << 20)	/* low while the card is busy */
#define SDHC_HOST_CTL		0x28
#define  HC_DMA_MASK		(3 << 3)
#define  HC_DMA_ADMA32		(2 << 3)	/* v4 mode: ADMA2, any width */
#define  HC_DMA_ADMA64		(3 << 3)
#define  HC_BUS_WIDTH_MASK	3	/* 0=1bit 1=4bit 2=8bit */
#define  HC_HISPD		(1 << 2)
#define SDHC_POWER_CTL		0x29
#define SDHC_CLOCK_CTL		0x2c
#define  CLK_INT_EN		(1 << 0)
#define  CLK_INT_STABLE		(1 << 1)
#define  CLK_SD_EN		(1 << 2)
#define SDHC_TIMEOUT_CTL	0x2e
#define SDHC_SOFTWARE_RESET	0x2f
#define  RESET_ALL		(1 << 0)
#define  RESET_CMD		(1 << 1)
#define  RESET_DAT		(1 << 2)
#define SDHC_NINTR_STATUS	0x30
#define  NI_CMD_COMPLETE	(1 << 0)
#define  NI_XFER_COMPLETE	(1 << 1)
#define  NI_DMA			(1 << 3)
#define  NI_BUF_WR_READY	(1 << 4)
#define  NI_BUF_RD_READY	(1 << 5)
#define  NI_ERROR		(1 << 15)
#define SDHC_EINTR_STATUS	0x32
#define  EI_ACMD12		(1 << 8)
#define  EI_ADMA		(1 << 9)
#define SDHC_NINTR_STATUS_EN	0x34
#define SDHC_EINTR_STATUS_EN	0x36
#define SDHC_NINTR_SIGNAL_EN	0x38
#define SDHC_EINTR_SIGNAL_EN	0x3a
#define SDHC_ACMD12_ERR		0x3c
#define SDHC_HOST_CTL2		0x3e
#define  HC2_V4			(1 << 12)
#define  HC2_64BIT_ADDR		(1 << 13)
#define  HC2_UHS_MASK		7	/* bits 2:0 */
#define  HC2_UHS_SDR104		3	/* also used for eMMC HS200/HS400 */
#define  HC2_UHS_DDR50		4	/* also used for eMMC DDR52 */
#define SDHC_CAPABILITIES	0x40
#define  CAP_ADMA2		(1U << 19)
#define  CAP_64BIT		(1U << 28)
#define SDHC_ADMA_ERR		0x54
#define SDHC_ADMA_ADDR_LO	0x58
#define SDHC_ADMA_ADDR_HI	0x5c
#define SDHC_HOST_VERSION	0xfe	/* low byte: 0 = 1.00, 1 = 2.00, ... */

/* sdhci-msm-v5 vendor registers in the hc space */
#define MSM_CORE_VENDOR_SPEC	0x20c
#define MSM_CORE_DLL_CONFIG	0x200
#define MSM_CORE_DLL_CONFIG_2	0x254
#define MSM_CORE_DLL_CONFIG_3	0x258
#define MSM_CORE_DDR_CONFIG	0x25c
#define  MSM_CLK_PWRSAVE	(1 << 1)
#define  MSM_DLL_RST		(1 << 30)
#define  MSM_DLL_PDN		(1 << 29)
#define  MSM_DLL_EN		(1 << 16)
#define  MSM_DLL_LOCK		(1 << 7)

#define MMC_SWITCH		6
#define MMC_SEND_STATUS		13

/* ADMA2 descriptor attribute bits */
#define ADMA2_VALID		(1 << 0)
#define ADMA2_END		(1 << 1)
#define ADMA2_TRAN		(2 << 4)

#define MMC_STOP_TRANSMISSION	12
#define MMC_SEND_EXT_CSD	8
#define MMC_READ_SINGLE		17
#define MMC_READ_MULTIPLE	18
#define MMC_WRITE_SINGLE	24
#define MMC_WRITE_MULTIPLE	25
#endif
