// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright (C) 2019 Genesys Logic, Inc.
 *
 * Authors: Ben Chuang <ben.chuang@genesyslogic.com.tw>
 *
 * Version: v0.9.0 (2019-08-08)
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/pci.h>
#include <linux/mmc/mmc.h>
#include <linux/delay.h>
#include <linux/of.h>
#include <linux/iopoll.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include "sdhci.h"
#include "sdhci-cqhci.h"
#include "sdhci-pci.h"
#include "cqhci.h"
#include "sdhci-uhs2.h"

/*  Genesys Logic extra registers */
#define SDHCI_GLI_9750_WT         0x800
#define   SDHCI_GLI_9750_WT_EN      BIT(0)
#define   GLI_9750_WT_EN_ON	    0x1
#define   GLI_9750_WT_EN_OFF	    0x0

#define SDHCI_GLI_9750_CFG2          0x848
#define   SDHCI_GLI_9750_CFG2_L1DLY    GENMASK(28, 24)
#define   GLI_9750_CFG2_L1DLY_VALUE    0x1F

#define SDHCI_GLI_9750_DRIVING      0x860
#define   SDHCI_GLI_9750_DRIVING_1    GENMASK(11, 0)
#define   SDHCI_GLI_9750_DRIVING_2    GENMASK(27, 26)
#define   GLI_9750_DRIVING_1_VALUE    0xFFF
#define   GLI_9750_DRIVING_2_VALUE    0x3
#define   SDHCI_GLI_9750_SEL_1        BIT(29)
#define   SDHCI_GLI_9750_SEL_2        BIT(31)
#define   SDHCI_GLI_9750_ALL_RST      (BIT(24)|BIT(25)|BIT(28)|BIT(30))

#define SDHCI_GLI_9750_PLL	      0x864
#define   SDHCI_GLI_9750_PLL_LDIV       GENMASK(9, 0)
#define   SDHCI_GLI_9750_PLL_PDIV       GENMASK(14, 12)
#define   SDHCI_GLI_9750_PLL_DIR        BIT(15)
#define   SDHCI_GLI_9750_PLL_TX2_INV    BIT(23)
#define   SDHCI_GLI_9750_PLL_TX2_DLY    GENMASK(22, 20)
#define   GLI_9750_PLL_TX2_INV_VALUE    0x1
#define   GLI_9750_PLL_TX2_DLY_VALUE    0x0
#define   SDHCI_GLI_9750_PLLSSC_STEP    GENMASK(28, 24)
#define   SDHCI_GLI_9750_PLLSSC_EN      BIT(31)

#define SDHCI_GLI_9750_PLLSSC        0x86C
#define   SDHCI_GLI_9750_PLLSSC_PPM    GENMASK(31, 16)

#define SDHCI_GLI_9750_SW_CTRL      0x874
#define   SDHCI_GLI_9750_SW_CTRL_4    GENMASK(7, 6)
#define   GLI_9750_SW_CTRL_4_VALUE    0x3

#define SDHCI_GLI_9750_MISC            0x878
#define   SDHCI_GLI_9750_MISC_TX1_INV    BIT(2)
#define   SDHCI_GLI_9750_MISC_RX_INV     BIT(3)
#define   SDHCI_GLI_9750_MISC_TX1_DLY    GENMASK(6, 4)
#define   GLI_9750_MISC_TX1_INV_VALUE    0x0
#define   GLI_9750_MISC_RX_INV_ON        0x1
#define   GLI_9750_MISC_RX_INV_OFF       0x0
#define   GLI_9750_MISC_RX_INV_VALUE     GLI_9750_MISC_RX_INV_OFF
#define   GLI_9750_MISC_TX1_DLY_VALUE    0x5
#define   SDHCI_GLI_9750_MISC_SSC_OFF    BIT(26)

#define SDHCI_GLI_9750_GM_BURST_SIZE		  0x510
#define   SDHCI_GLI_9750_GM_BURST_SIZE_R_OSRC_LMT  GENMASK(17, 16)

#define SDHCI_GLI_9750_TUNING_CONTROL	          0x540
#define   SDHCI_GLI_9750_TUNING_CONTROL_EN          BIT(4)
#define   GLI_9750_TUNING_CONTROL_EN_ON             0x1
#define   GLI_9750_TUNING_CONTROL_EN_OFF            0x0
#define   SDHCI_GLI_9750_TUNING_CONTROL_GLITCH_1    BIT(16)
#define   SDHCI_GLI_9750_TUNING_CONTROL_GLITCH_2    GENMASK(20, 19)
#define   GLI_9750_TUNING_CONTROL_GLITCH_1_VALUE    0x1
#define   GLI_9750_TUNING_CONTROL_GLITCH_2_VALUE    0x2

#define SDHCI_GLI_9750_TUNING_PARAMETERS           0x544
#define   SDHCI_GLI_9750_TUNING_PARAMETERS_RX_DLY    GENMASK(2, 0)
#define   GLI_9750_TUNING_PARAMETERS_RX_DLY_VALUE    0x1

#define SDHCI_GLI_9763E_CTRL_HS400  0x7

#define SDHCI_GLI_9763E_HS400_ES_REG      0x52C
#define   SDHCI_GLI_9763E_HS400_ES_BIT      BIT(8)

#define PCIE_GLI_9763E_VHS	 0x884
#define   GLI_9763E_VHS_REV	   GENMASK(19, 16)
#define   GLI_9763E_VHS_REV_R      0x0
#define   GLI_9763E_VHS_REV_M      0x1
#define   GLI_9763E_VHS_REV_W      0x2
#define PCIE_GLI_9763E_MB	 0x888
#define   GLI_9763E_MB_CMDQ_OFF	   BIT(19)
#define   GLI_9763E_MB_ERP_ON      BIT(7)
#define PCIE_GLI_9763E_SCR	 0x8E0
#define   GLI_9763E_SCR_AXI_REQ	   BIT(9)

#define PCIE_GLI_9763E_CFG       0x8A0
#define   GLI_9763E_CFG_LPSN_DIS   BIT(12)

#define PCIE_GLI_9763E_CFG2      0x8A4
#define   GLI_9763E_CFG2_L1DLY     GENMASK(28, 19)
#define   GLI_9763E_CFG2_L1DLY_MID 0x54

#define PCIE_GLI_9763E_MMC_CTRL  0x960
#define   GLI_9763E_HS400_SLOW     BIT(3)

#define PCIE_GLI_9763E_CLKRXDLY  0x934
#define   GLI_9763E_HS400_RXDLY    GENMASK(31, 28)
#define   GLI_9763E_HS400_RXDLY_5  0x5

#define SDHCI_GLI_9763E_CQE_BASE_ADDR	 0x200
#define GLI_9763E_CQE_TRNS_MODE	   (SDHCI_TRNS_MULTI | \
				    SDHCI_TRNS_BLK_CNT_EN | \
				    SDHCI_TRNS_DMA)

#define PCI_GLI_9755_WT       0x800
#define   PCI_GLI_9755_WT_EN    BIT(0)
#define   GLI_9755_WT_EN_ON     0x1
#define   GLI_9755_WT_EN_OFF    0x0

#define PCI_GLI_9755_PECONF   0x44
#define   PCI_GLI_9755_LFCLK    GENMASK(14, 12)
#define   PCI_GLI_9755_DMACLK   BIT(29)
#define   PCI_GLI_9755_INVERT_CD  BIT(30)
#define   PCI_GLI_9755_INVERT_WP  BIT(31)

#define PCI_GLI_9755_CFG2          0x48
#define   PCI_GLI_9755_CFG2_L1DLY    GENMASK(28, 24)
#define   GLI_9755_CFG2_L1DLY_VALUE  0x1F

#define PCI_GLI_9755_DRIVING        0x60
#define   PCI_GLI_9755_DRIVING_D0     GENMASK(3, 0)
#define   PCI_GLI_9755_DRIVING_D1     GENMASK(7, 4)
#define   PCI_GLI_9755_DRIVING_D2     GENMASK(11, 8)
#define   PCI_GLI_9755_DRIVING_D3     GENMASK(15, 12)
#define   PCI_GLI_9755_DRIVING_CMD    GENMASK(19, 16)
#define   PCI_GLI_9755_DRIVING_CLK    GENMASK(23, 20)
#define   PCI_GLI_9755_ALL_RST        BIT(24)
#define   PCI_GLI_9755_UHS1_VOLT_SEL  GENMASK(27, 26)
#define   PCI_GLI_9755_UHS2_VOLT_SEL  GENMASK(31, 28)

#define PCI_GLI_9755_PLL            0x64
#define   PCI_GLI_9755_PLL_LDIV       GENMASK(9, 0)
#define   PCI_GLI_9755_PLL_RST_11     BIT(11)
#define   PCI_GLI_9755_PLL_PDIV       GENMASK(14, 12)
#define   PCI_GLI_9755_PLL_DIR        BIT(15)
#define   PCI_GLI_9755_PLL_TX2_DLY    GENMASK(22, 20)
#define   PCI_GLI_9755_PLL_TX2_INV    BIT(23)
#define   PCI_GLI_9755_PLLSSC_STEP    GENMASK(28, 24)
#define   PCI_GLI_9755_PLL_RST_30     BIT(30)
#define   PCI_GLI_9755_PLLSSC_EN      BIT(31)

#define PCI_GLI_9755_PLLSSC        0x68
#define   PCI_GLI_9755_PLLSSC_PPM    GENMASK(15, 0)
#define   PCI_GLI_9755_PLLSSC_LAYER_VER       GENMASK(22, 20)
#define   PCI_GLI_9755_PLLSSC_LAYER_VER_MASK  GENMASK(23, 20)
#define   PCI_GLI_9755_PLLSSC_RTL             BIT(24)
#define   GLI_9755_PLLSSC_RTL_VALUE           0x1
#define   PCI_GLI_9755_PLLSSC_TRANS_PASS      BIT(27)
#define   GLI_9755_PLLSSC_TRANS_PASS_VALUE    0x1
#define   PCI_GLI_9755_PLLSSC_RECV            GENMASK(29, 28)
#define   GLI_9755_PLLSSC_RECV_VALUE          0x0
#define   PCI_GLI_9755_PLLSSC_TRAN            GENMASK(31, 30)
#define   GLI_9755_PLLSSC_TRAN_VALUE          0x3

#define PCI_GLI_9755_UHS2_PLL            0x6C
#define   PCI_GLI_9755_UHS2_PLL_SSC        GENMASK(9, 8)
#define   GLI_9755_UHS2_PLL_SSC_VALUE      0x0
#define   PCI_GLI_9755_UHS2_PLL_DELAY      BIT(18)
#define   GLI_9755_UHS2_PLL_DELAY_VALUE    0x1
#define   PCI_GLI_9755_UHS2_PLL_PDRST      BIT(27)
#define   GLI_9755_UHS2_PLL_PDRST_VALUE    0x1

#define PCI_GLI_9755_SerDes  0x70
#define   PCI_GLI_9755_UHS2_SERDES_INTR       GENMASK(2, 0)
#define   GLI_9755_UHS2_SERDES_INTR_VALUE     0x3
#define   PCI_GLI_9755_UHS2_SERDES_ZC1        BIT(3)
#define   GLI_9755_UHS2_SERDES_ZC1_VALUE      0x0
#define   PCI_GLI_9755_UHS2_SERDES_ZC2        GENMASK(7, 4)
#define   GLI_9755_UHS2_SERDES_ZC2_DEFAULT    0xB
#define   GLI_9755_UHS2_SERDES_ZC2_SANDISK    0x0
#define PCI_GLI_9755_SCP_DIS   BIT(19)
#define   PCI_GLI_9755_UHS2_SERDES_RX_SENS    GENMASK(22, 20)
#define   PCI_GLI_9755_UHS2_SERDES_TRAN       GENMASK(27, 24)
#define   GLI_9755_UHS2_SERDES_TRAN_VALUE     0xC
#define   PCI_GLI_9755_UHS2_SERDES_RECV       GENMASK(31, 28)
#define   GLI_9755_UHS2_SERDES_RECV_VALUE     0xF

#define PCI_GLI_9755_MISC	    0x78
#define   PCI_GLI_9755_MISC_TX1_INV    BIT(2)
#define   PCI_GLI_9755_MISC_RX_INV     BIT(3)
#define   PCI_GLI_9755_MISC_TX1_DLY    GENMASK(6, 4)
#define   PCI_GLI_9755_MISC_SSC_OFF    BIT(26)

#define SDHCI_GLI_9755_TUNING_CONTROL		0x540
#define   SDHCI_GLI_9755_TUNING_CONTROL_EN	BIT(4)

#define SDHCI_GLI_9755_TUNING_PARAMETERS	0x544
#define   SDHCI_GLI_9755_TUNING_PARAMETERS_RX_DLY	GENMASK(2, 0)

#define SDHCI_GLI_9767_SD_HOST_OPERATION_CTL				0x508
#define   SDHCI_GLI_9767_SD_HOST_OPERATION_CTL_CMD_CONFLICT_CHECK	  BIT(0)
#define   SDHCI_GLI_9767_SD_HOST_OPERATION_CTL_DEBOUNCE			  GENMASK(21, 16)
#define   SDHCI_GLI_9767_SD_HOST_OPERATION_CTL_DEBOUNCE_PLUG_IN_VALUE	  0x05
#define   SDHCI_GLI_9767_SD_HOST_OPERATION_CTL_DEBOUNCE_PLUG_OUT_VALUE	  0x3F
#define   SDHCI_GLI_9767_SD_HOST_OPERATION_CTL_DEBOUNCE_SCALE		  GENMASK(23, 22)
#define   SDHCI_GLI_9767_SD_HOST_OPERATION_CTL_DEBOUNCE_SCALE_1MS	  0x2
#define   SDHCI_GLI_9767_SD_HOST_OPERATION_CTL_DEBOUNCE_SCALE_10MS	  0x3

#define SDHCI_GLI_9767_GM_BURST_SIZE			0x510
#define   SDHCI_GLI_9767_GM_BURST_SIZE_AXI_ALWAYS_SET	  BIT(8)

#define PCIE_GLI_9767_VHS	0x884
#define   GLI_9767_VHS_REV	  GENMASK(19, 16)
#define   GLI_9767_VHS_REV_R	  0x0
#define   GLI_9767_VHS_REV_M	  0x1
#define   GLI_9767_VHS_REV_W	  0x2

#define PCIE_GLI_9767_COM_MAILBOX		0x888
#define   PCIE_GLI_9767_COM_MAILBOX_SSC_EN	  BIT(1)

#define PCIE_GLI_9767_CFG		0x8A0
#define   PCIE_GLI_9767_CFG_LOW_PWR_OFF	  BIT(12)

#define PCIE_GLI_9767_COMBO_MUX_CTL			0x8C8
#define   PCIE_GLI_9767_COMBO_MUX_CTL_RST_EN		  BIT(6)
#define   PCIE_GLI_9767_COMBO_MUX_CTL_WAIT_PERST_EN	  BIT(10)

#define PCIE_GLI_9767_UHS2_STS				0x8CC
#define   PCIE_GLI_9767_UHS2_STS_WAKEUP_ACTIVATE	  BIT(13)

#define PCIE_GLI_9767_PWR_MACRO_CTL					0x8D0
#define   PCIE_GLI_9767_PWR_MACRO_CTL_LOW_VOLTAGE			  GENMASK(3, 0)
#define   PCIE_GLI_9767_PWR_MACRO_CTL_LD0_LOW_OUTPUT_VOLTAGE		  GENMASK(15, 12)
#define   PCIE_GLI_9767_PWR_MACRO_CTL_LD0_LOW_OUTPUT_VOLTAGE_VALUE	  0x7
#define   PCIE_GLI_9767_PWR_MACRO_CTL_RCLK_AMPLITUDE_CTL		  GENMASK(29, 28)
#define   PCIE_GLI_9767_PWR_MACRO_CTL_RCLK_AMPLITUDE_CTL_VALUE		  0x3

#define PCIE_GLI_9767_SCR				0x8E0
#define   PCIE_GLI_9767_SCR_AUTO_AXI_W_BURST		  BIT(6)
#define   PCIE_GLI_9767_SCR_AUTO_AXI_R_BURST		  BIT(7)
#define   PCIE_GLI_9767_SCR_AXI_REQ			  BIT(9)
#define   PCIE_GLI_9767_SCR_CARD_DET_PWR_SAVING_EN	  BIT(10)
#define   PCIE_GLI_9767_SCR_SYSTEM_CLK_SELECT_MODE0	  BIT(16)
#define   PCIE_GLI_9767_SCR_SYSTEM_CLK_SELECT_MODE1	  BIT(17)
#define   PCIE_GLI_9767_SCR_CORE_PWR_D3_OFF		  BIT(21)
#define   PCIE_GLI_9767_SCR_CFG_RST_DATA_LINK_DOWN	  BIT(30)

#define PCIE_GLI_9767_RESET_REG				0x8E4
#define   PCIE_GLI_9767_RESET_REG_SD_HOST_SW_RESET	  BIT(0)

#define PCIE_GLI_9767_UHS2_PHY_SET_REG1				0x90C
#define   PCIE_GLI_9767_UHS2_PHY_SET_REG1_SERDES_INTR		  GENMASK(31, 29)
#define   PCIE_GLI_9767_UHS2_PHY_SET_REG1_SERDES_INTR_VALUE	  0x3

#define PCIE_GLI_9767_SDHC_CAP			0x91C
#define   PCIE_GLI_9767_SDHC_CAP_SDEI_RESULT	  BIT(5)

#define PCIE_GLI_9767_SD_PLL_CTL			0x938
#define   PCIE_GLI_9767_SD_PLL_CTL_PLL_LDIV		  GENMASK(9, 0)
#define   PCIE_GLI_9767_SD_PLL_CTL_PLL_PDIV		  GENMASK(15, 12)
#define   PCIE_GLI_9767_SD_PLL_CTL_PLL_DIR_EN		  BIT(16)
#define   PCIE_GLI_9767_SD_PLL_CTL_SSC_EN		  BIT(19)
#define   PCIE_GLI_9767_SD_PLL_CTL_SSC_STEP_SETTING	  GENMASK(28, 24)

#define PCIE_GLI_9767_SD_PLL_CTL2		0x93C
#define   PCIE_GLI_9767_SD_PLL_CTL2_PLLSSC_PPM	  GENMASK(31, 16)

#define PCIE_GLI_9767_SD_EXPRESS_CTL			0x940
#define   PCIE_GLI_9767_SD_EXPRESS_CTL_SDEI_EXE		  BIT(0)
#define   PCIE_GLI_9767_SD_EXPRESS_CTL_SD_EXPRESS_MODE	  BIT(1)

#define PCIE_GLI_9767_SD_DATA_MULTI_CTL				0x944
#define   PCIE_GLI_9767_SD_DATA_MULTI_CTL_SELECT_UHS2		  BIT(5)
#define   PCIE_GLI_9767_SD_DATA_MULTI_CTL_UHS2_SWITCH_CTL	  BIT(8)
#define   PCIE_GLI_9767_SD_DATA_MULTI_CTL_DISCONNECT_TIME	  GENMASK(23, 16)
#define   PCIE_GLI_9767_SD_DATA_MULTI_CTL_DISCONNECT_TIME_VALUE	  0x64

#define PCIE_GLI_9767_UHS2_PHY_SET_REG2					0x948
#define   PCIE_GLI_9767_UHS2_PHY_SET_REG2_SSC_PPM_SETTING		  GENMASK(22, 21)
#define   PCIE_GLI_9767_UHS2_PHY_SET_REG2_SSC_PPM_SETTING_VALUE		  0x0

#define PCIE_GLI_9767_NORMAL_ERR_INT_STATUS_REG2			0x950
#define   PCIE_GLI_9767_NORMAL_ERR_INT_STATUS_REG2_SDEI_COMPLETE	  BIT(0)

#define PCIE_GLI_9767_NORMAL_ERR_INT_STATUS_EN_REG2				0x954
#define   PCIE_GLI_9767_NORMAL_ERR_INT_STATUS_EN_REG2_SDEI_COMPLETE_STATUS_EN	  BIT(0)

#define PCIE_GLI_9767_NORMAL_ERR_INT_SIGNAL_EN_REG2				0x958
#define   PCIE_GLI_9767_NORMAL_ERR_INT_SIGNAL_EN_REG2_SDEI_COMPLETE_SIGNAL_EN	  BIT(0)

#define PCIE_GLI_9767_UHS2_CTL1				0x95C
#define   PCIE_GLI_9767_UHS2_CTL1_TRANS_PASS		  BIT(5)
#define   PCIE_GLI_9767_UHS2_CTL1_TRANS_PASS_VALUE	  0x1
#define   PCIE_GLI_9767_UHS2_CTL1_DECODING_CTL		  BIT(6)
#define   PCIE_GLI_9767_UHS2_CTL1_DECODING_CTL_VALUE	  0x1
#define   PCIE_GLI_9767_UHS2_CTL1_SERDES_TRAN		  GENMASK(10, 7)
#define   PCIE_GLI_9767_UHS2_CTL1_SERDES_TRAN_VALUE	  0x3
#define   PCIE_GLI_9767_UHS2_CTL1_SERDES_RECV		  GENMASK(14, 11)
#define   PCIE_GLI_9767_UHS2_CTL1_SERDES_RECV_VALUE	  0xf
#define   PCIE_GLI_9767_UHS2_CTL1_DIR_TRANS		  GENMASK(16, 15)
#define   PCIE_GLI_9767_UHS2_CTL1_DIR_TRANS_VALUE	  0x0
#define   PCIE_GLI_9767_UHS2_CTL1_DIR_RECV		  GENMASK(18, 17)
#define   PCIE_GLI_9767_UHS2_CTL1_DIR_RECV_VALUE	  0x0
#define   PCIE_GLI_9767_UHS2_CTL1_PDRST			  BIT(25)
#define   PCIE_GLI_9767_UHS2_CTL1_PDRST_VALUE		  0x1

#define PCIE_GLI_9767_UHS2_CTL2			0x964
#define   PCIE_GLI_9767_UHS2_CTL2_ZC		  GENMASK(3, 0)
#define   PCIE_GLI_9767_UHS2_CTL2_ZC_VALUE	  0xb
#define   PCIE_GLI_9767_UHS2_CTL2_ZC_CTL	  BIT(6)
#define   PCIE_GLI_9767_UHS2_CTL2_ZC_CTL_VALUE	  0x1
#define   PCIE_GLI_9767_UHS2_CTL2_FORCE_PHY_RESETN	BIT(13)
#define   PCIE_GLI_9767_UHS2_CTL2_FORCE_RESETN_VALUE	BIT(14)

#define GLI_MAX_TUNING_LOOP 40

/* Genesys Logic chipset */
static void sdhci_gli_mask_replay_timer_timeout(struct pci_dev *pdev)
{
	int aer;
	u32 value;

	/* mask the replay timer timeout of AER */
	aer = pci_find_ext_capability(pdev, PCI_EXT_CAP_ID_ERR);
	if (aer) {
		pci_read_config_dword(pdev, aer + PCI_ERR_COR_MASK, &value);
		value |= PCI_ERR_COR_REP_TIMER;
		pci_write_config_dword(pdev, aer + PCI_ERR_COR_MASK, value);
	}
}

static inline void gl9750_wt_on(struct sdhci_host *host)
{
	u32 wt_value;
	u32 wt_enable;

	wt_value = sdhci_readl(host, SDHCI_GLI_9750_WT);
	wt_enable = FIELD_GET(SDHCI_GLI_9750_WT_EN, wt_value);

	if (wt_enable == GLI_9750_WT_EN_ON)
		return;

	wt_value &= ~SDHCI_GLI_9750_WT_EN;
	wt_value |= FIELD_PREP(SDHCI_GLI_9750_WT_EN, GLI_9750_WT_EN_ON);

	sdhci_writel(host, wt_value, SDHCI_GLI_9750_WT);
}

static inline void gl9750_wt_off(struct sdhci_host *host)
{
	u32 wt_value;
	u32 wt_enable;

	wt_value = sdhci_readl(host, SDHCI_GLI_9750_WT);
	wt_enable = FIELD_GET(SDHCI_GLI_9750_WT_EN, wt_value);

	if (wt_enable == GLI_9750_WT_EN_OFF)
		return;

	wt_value &= ~SDHCI_GLI_9750_WT_EN;
	wt_value |= FIELD_PREP(SDHCI_GLI_9750_WT_EN, GLI_9750_WT_EN_OFF);

	sdhci_writel(host, wt_value, SDHCI_GLI_9750_WT);
}

static void gli_set_9750(struct sdhci_host *host)
{
	u32 driving_value;
	u32 pll_value;
	u32 sw_ctrl_value;
	u32 misc_value;
	u32 parameter_value;
	u32 control_value;
	u32 burst_value;
	u16 ctrl2;

	gl9750_wt_on(host);

	/* clear R_OSRC_Lmt to avoid DMA write corruption */
	burst_value = sdhci_readl(host, SDHCI_GLI_9750_GM_BURST_SIZE);
	burst_value &= ~SDHCI_GLI_9750_GM_BURST_SIZE_R_OSRC_LMT;
	sdhci_writel(host, burst_value, SDHCI_GLI_9750_GM_BURST_SIZE);

	driving_value = sdhci_readl(host, SDHCI_GLI_9750_DRIVING);
	pll_value = sdhci_readl(host, SDHCI_GLI_9750_PLL);
	sw_ctrl_value = sdhci_readl(host, SDHCI_GLI_9750_SW_CTRL);
	misc_value = sdhci_readl(host, SDHCI_GLI_9750_MISC);
	parameter_value = sdhci_readl(host, SDHCI_GLI_9750_TUNING_PARAMETERS);
	control_value = sdhci_readl(host, SDHCI_GLI_9750_TUNING_CONTROL);

	driving_value &= ~(SDHCI_GLI_9750_DRIVING_1);
	driving_value &= ~(SDHCI_GLI_9750_DRIVING_2);
	driving_value |= FIELD_PREP(SDHCI_GLI_9750_DRIVING_1,
				    GLI_9750_DRIVING_1_VALUE);
	driving_value |= FIELD_PREP(SDHCI_GLI_9750_DRIVING_2,
				    GLI_9750_DRIVING_2_VALUE);
	driving_value &= ~(SDHCI_GLI_9750_SEL_1|SDHCI_GLI_9750_SEL_2|SDHCI_GLI_9750_ALL_RST);
	driving_value |= SDHCI_GLI_9750_SEL_2;
	sdhci_writel(host, driving_value, SDHCI_GLI_9750_DRIVING);

	sw_ctrl_value &= ~SDHCI_GLI_9750_SW_CTRL_4;
	sw_ctrl_value |= FIELD_PREP(SDHCI_GLI_9750_SW_CTRL_4,
				    GLI_9750_SW_CTRL_4_VALUE);
	sdhci_writel(host, sw_ctrl_value, SDHCI_GLI_9750_SW_CTRL);

	/* reset the tuning flow after reinit and before starting tuning */
	pll_value &= ~SDHCI_GLI_9750_PLL_TX2_INV;
	pll_value &= ~SDHCI_GLI_9750_PLL_TX2_DLY;
	pll_value |= FIELD_PREP(SDHCI_GLI_9750_PLL_TX2_INV,
				GLI_9750_PLL_TX2_INV_VALUE);
	pll_value |= FIELD_PREP(SDHCI_GLI_9750_PLL_TX2_DLY,
				GLI_9750_PLL_TX2_DLY_VALUE);

	misc_value &= ~SDHCI_GLI_9750_MISC_TX1_INV;
	misc_value &= ~SDHCI_GLI_9750_MISC_RX_INV;
	misc_value &= ~SDHCI_GLI_9750_MISC_TX1_DLY;
	misc_value |= FIELD_PREP(SDHCI_GLI_9750_MISC_TX1_INV,
				 GLI_9750_MISC_TX1_INV_VALUE);
	misc_value |= FIELD_PREP(SDHCI_GLI_9750_MISC_RX_INV,
				 GLI_9750_MISC_RX_INV_VALUE);
	misc_value |= FIELD_PREP(SDHCI_GLI_9750_MISC_TX1_DLY,
				 GLI_9750_MISC_TX1_DLY_VALUE);

	parameter_value &= ~SDHCI_GLI_9750_TUNING_PARAMETERS_RX_DLY;
	parameter_value |= FIELD_PREP(SDHCI_GLI_9750_TUNING_PARAMETERS_RX_DLY,
				      GLI_9750_TUNING_PARAMETERS_RX_DLY_VALUE);

	control_value &= ~SDHCI_GLI_9750_TUNING_CONTROL_GLITCH_1;
	control_value &= ~SDHCI_GLI_9750_TUNING_CONTROL_GLITCH_2;
	control_value |= FIELD_PREP(SDHCI_GLI_9750_TUNING_CONTROL_GLITCH_1,
				    GLI_9750_TUNING_CONTROL_GLITCH_1_VALUE);
	control_value |= FIELD_PREP(SDHCI_GLI_9750_TUNING_CONTROL_GLITCH_2,
				    GLI_9750_TUNING_CONTROL_GLITCH_2_VALUE);

	sdhci_writel(host, pll_value, SDHCI_GLI_9750_PLL);
	sdhci_writel(host, misc_value, SDHCI_GLI_9750_MISC);

	/* disable tuned clk */
	ctrl2 = sdhci_readw(host, SDHCI_HOST_CONTROL2);
	ctrl2 &= ~SDHCI_CTRL_TUNED_CLK;
	sdhci_writew(host, ctrl2, SDHCI_HOST_CONTROL2);

	/* enable tuning parameters control */
	control_value &= ~SDHCI_GLI_9750_TUNING_CONTROL_EN;
	control_value |= FIELD_PREP(SDHCI_GLI_9750_TUNING_CONTROL_EN,
				    GLI_9750_TUNING_CONTROL_EN_ON);
	sdhci_writel(host, control_value, SDHCI_GLI_9750_TUNING_CONTROL);

	/* write tuning parameters */
	sdhci_writel(host, parameter_value, SDHCI_GLI_9750_TUNING_PARAMETERS);

	/* disable tuning parameters control */
	control_value &= ~SDHCI_GLI_9750_TUNING_CONTROL_EN;
	control_value |= FIELD_PREP(SDHCI_GLI_9750_TUNING_CONTROL_EN,
				    GLI_9750_TUNING_CONTROL_EN_OFF);
	sdhci_writel(host, control_value, SDHCI_GLI_9750_TUNING_CONTROL);

	/* clear tuned clk */
	ctrl2 = sdhci_readw(host, SDHCI_HOST_CONTROL2);
	ctrl2 &= ~SDHCI_CTRL_TUNED_CLK;
	sdhci_writew(host, ctrl2, SDHCI_HOST_CONTROL2);

	gl9750_wt_off(host);
}

static void gli_set_9750_rx_inv(struct sdhci_host *host, bool b)
{
	u32 misc_value;

	gl9750_wt_on(host);

	misc_value = sdhci_readl(host, SDHCI_GLI_9750_MISC);
	misc_value &= ~SDHCI_GLI_9750_MISC_RX_INV;
	if (b) {
		misc_value |= FIELD_PREP(SDHCI_GLI_9750_MISC_RX_INV,
					 GLI_9750_MISC_RX_INV_ON);
	} else {
		misc_value |= FIELD_PREP(SDHCI_GLI_9750_MISC_RX_INV,
					 GLI_9750_MISC_RX_INV_OFF);
	}
	sdhci_writel(host, misc_value, SDHCI_GLI_9750_MISC);

	gl9750_wt_off(host);
}

static int __sdhci_execute_tuning_9750(struct sdhci_host *host, u32 opcode)
{
	int i;
	int rx_inv;

	for (rx_inv = 0; rx_inv < 2; rx_inv++) {
		gli_set_9750_rx_inv(host, !!rx_inv);
		sdhci_start_tuning(host);

		for (i = 0; i < GLI_MAX_TUNING_LOOP; i++) {
			u16 ctrl;

			sdhci_send_tuning(host, opcode);

			if (!host->tuning_done) {
				sdhci_abort_tuning(host, opcode);
				break;
			}

			ctrl = sdhci_readw(host, SDHCI_HOST_CONTROL2);
			if (!(ctrl & SDHCI_CTRL_EXEC_TUNING)) {
				if (ctrl & SDHCI_CTRL_TUNED_CLK)
					return 0; /* Success! */
				break;
			}
		}
	}
	if (!host->tuning_done) {
		pr_info("%s: Tuning timeout, falling back to fixed sampling clock\n",
			mmc_hostname(host->mmc));
		return -ETIMEDOUT;
	}

	pr_info("%s: Tuning failed, falling back to fixed sampling clock\n",
		mmc_hostname(host->mmc));
	sdhci_reset_tuning(host);

	return -EAGAIN;
}

static int gl9750_execute_tuning(struct sdhci_host *host, u32 opcode)
{
	host->mmc->retune_period = 0;
	if (host->tuning_mode == SDHCI_TUNING_MODE_1)
		host->mmc->retune_period = host->tuning_count;

	gli_set_9750(host);
	host->tuning_err = __sdhci_execute_tuning_9750(host, opcode);
	sdhci_end_tuning(host);

	return 0;
}

static void gl9750_disable_ssc_pll(struct sdhci_host *host)
{
	u32 pll;

	gl9750_wt_on(host);
	pll = sdhci_readl(host, SDHCI_GLI_9750_PLL);
	pll &= ~(SDHCI_GLI_9750_PLL_DIR | SDHCI_GLI_9750_PLLSSC_EN);
	sdhci_writel(host, pll, SDHCI_GLI_9750_PLL);
	gl9750_wt_off(host);
}

static void gl9750_set_pll(struct sdhci_host *host, u8 dir, u16 ldiv, u8 pdiv)
{
	u32 pll;

	gl9750_wt_on(host);
	pll = sdhci_readl(host, SDHCI_GLI_9750_PLL);
	pll &= ~(SDHCI_GLI_9750_PLL_LDIV |
		 SDHCI_GLI_9750_PLL_PDIV |
		 SDHCI_GLI_9750_PLL_DIR);
	pll |= FIELD_PREP(SDHCI_GLI_9750_PLL_LDIV, ldiv) |
	       FIELD_PREP(SDHCI_GLI_9750_PLL_PDIV, pdiv) |
	       FIELD_PREP(SDHCI_GLI_9750_PLL_DIR, dir);
	sdhci_writel(host, pll, SDHCI_GLI_9750_PLL);
	gl9750_wt_off(host);

	/* wait for pll stable */
	mdelay(1);
}

static bool gl9750_ssc_enable(struct sdhci_host *host)
{
	u32 misc;
	u8 off;

	gl9750_wt_on(host);
	misc = sdhci_readl(host, SDHCI_GLI_9750_MISC);
	off = FIELD_GET(SDHCI_GLI_9750_MISC_SSC_OFF, misc);
	gl9750_wt_off(host);

	return !off;
}

static void gl9750_set_ssc(struct sdhci_host *host, u8 enable, u8 step, u16 ppm)
{
	u32 pll;
	u32 ssc;

	gl9750_wt_on(host);
	pll = sdhci_readl(host, SDHCI_GLI_9750_PLL);
	ssc = sdhci_readl(host, SDHCI_GLI_9750_PLLSSC);
	pll &= ~(SDHCI_GLI_9750_PLLSSC_STEP |
		 SDHCI_GLI_9750_PLLSSC_EN);
	ssc &= ~SDHCI_GLI_9750_PLLSSC_PPM;
	pll |= FIELD_PREP(SDHCI_GLI_9750_PLLSSC_STEP, step) |
	       FIELD_PREP(SDHCI_GLI_9750_PLLSSC_EN, enable);
	ssc |= FIELD_PREP(SDHCI_GLI_9750_PLLSSC_PPM, ppm);
	sdhci_writel(host, ssc, SDHCI_GLI_9750_PLLSSC);
	sdhci_writel(host, pll, SDHCI_GLI_9750_PLL);
	gl9750_wt_off(host);
}

static void gl9750_set_ssc_pll_205mhz(struct sdhci_host *host)
{
	bool enable = gl9750_ssc_enable(host);

	/* set pll to 205MHz and ssc */
	gl9750_set_ssc(host, enable, 0xF, 0x5A1D);
	gl9750_set_pll(host, 0x1, 0x246, 0x0);
}

static void gl9750_set_ssc_pll_100mhz(struct sdhci_host *host)
{
	bool enable = gl9750_ssc_enable(host);

	/* set pll to 100MHz and ssc */
	gl9750_set_ssc(host, enable, 0xE, 0x51EC);
	gl9750_set_pll(host, 0x1, 0x244, 0x1);
}

static void gl9750_set_ssc_pll_50mhz(struct sdhci_host *host)
{
	bool enable = gl9750_ssc_enable(host);

	/* set pll to 50MHz and ssc */
	gl9750_set_ssc(host, enable, 0xE, 0x51EC);
	gl9750_set_pll(host, 0x1, 0x244, 0x3);
}

static void sdhci_gl9750_set_clock(struct sdhci_host *host, unsigned int clock)
{
	struct mmc_ios *ios = &host->mmc->ios;
	u16 clk;

	host->mmc->actual_clock = 0;

	gl9750_disable_ssc_pll(host);
	sdhci_writew(host, 0, SDHCI_CLOCK_CONTROL);

	if (clock == 0)
		return;

	clk = sdhci_calc_clk(host, clock, &host->mmc->actual_clock);
	if (clock == 200000000 && ios->timing == MMC_TIMING_UHS_SDR104) {
		host->mmc->actual_clock = 205000000;
		gl9750_set_ssc_pll_205mhz(host);
	} else if (clock == 100000000) {
		gl9750_set_ssc_pll_100mhz(host);
	} else if (clock == 50000000) {
		gl9750_set_ssc_pll_50mhz(host);
	}

	sdhci_enable_clk(host, clk);
}

static void gl9750_hw_setting(struct sdhci_host *host)
{
	struct sdhci_pci_slot *slot = sdhci_priv(host);
	struct pci_dev *pdev;
	u32 value;

	pdev = slot->chip->pdev;

	gl9750_wt_on(host);

	value = sdhci_readl(host, SDHCI_GLI_9750_CFG2);
	value &= ~SDHCI_GLI_9750_CFG2_L1DLY;
	/* set ASPM L1 entry delay to 7.9us */
	value |= FIELD_PREP(SDHCI_GLI_9750_CFG2_L1DLY,
			    GLI_9750_CFG2_L1DLY_VALUE);
	sdhci_writel(host, value, SDHCI_GLI_9750_CFG2);

	/* toggle PM state to allow GL9750 to enter ASPM L1.2 */
	pci_set_power_state(pdev, PCI_D3hot);
	pci_set_power_state(pdev, PCI_D0);

	/* mask the replay timer timeout of AER */
	sdhci_gli_mask_replay_timer_timeout(pdev);

	gl9750_wt_off(host);
}

static void gli_pcie_enable_msi(struct sdhci_pci_slot *slot)
{
	int ret;

	ret = pci_alloc_irq_vectors(slot->chip->pdev, 1, 1,
				    PCI_IRQ_MSI | PCI_IRQ_MSIX);
	if (ret < 0) {
		pr_warn("%s: enable PCI MSI failed, error=%d\n",
		       mmc_hostname(slot->host->mmc), ret);
		return;
	}

	slot->host->irq = pci_irq_vector(slot->chip->pdev, 0);
}

static inline void gl9755_wt_on(struct pci_dev *pdev)
{
	u32 wt_value;
	u32 wt_enable;

	pci_read_config_dword(pdev, PCI_GLI_9755_WT, &wt_value);
	wt_enable = FIELD_GET(PCI_GLI_9755_WT_EN, wt_value);

	if (wt_enable == GLI_9755_WT_EN_ON)
		return;

	wt_value &= ~PCI_GLI_9755_WT_EN;
	wt_value |= FIELD_PREP(PCI_GLI_9755_WT_EN, GLI_9755_WT_EN_ON);

	pci_write_config_dword(pdev, PCI_GLI_9755_WT, wt_value);
}

static inline void gl9755_wt_off(struct pci_dev *pdev)
{
	u32 wt_value;
	u32 wt_enable;

	pci_read_config_dword(pdev, PCI_GLI_9755_WT, &wt_value);
	wt_enable = FIELD_GET(PCI_GLI_9755_WT_EN, wt_value);

	if (wt_enable == GLI_9755_WT_EN_OFF)
		return;

	wt_value &= ~PCI_GLI_9755_WT_EN;
	wt_value |= FIELD_PREP(PCI_GLI_9755_WT_EN, GLI_9755_WT_EN_OFF);

	pci_write_config_dword(pdev, PCI_GLI_9755_WT, wt_value);
}

static void gl9755_disable_ssc_pll(struct pci_dev *pdev)
{
	u32 pll;

	gl9755_wt_on(pdev);
	pci_read_config_dword(pdev, PCI_GLI_9755_PLL, &pll);
	pll &= ~(PCI_GLI_9755_PLL_DIR | PCI_GLI_9755_PLLSSC_EN);
	pci_write_config_dword(pdev, PCI_GLI_9755_PLL, pll);
	gl9755_wt_off(pdev);
}

static void gl9755_set_pll(struct pci_dev *pdev, u8 dir, u16 ldiv, u8 pdiv)
{
	u32 pll;

	gl9755_wt_on(pdev);
	pci_read_config_dword(pdev, PCI_GLI_9755_PLL, &pll);
	pll &= ~(PCI_GLI_9755_PLL_LDIV |
		 PCI_GLI_9755_PLL_PDIV |
		 PCI_GLI_9755_PLL_DIR);
	pll |= FIELD_PREP(PCI_GLI_9755_PLL_LDIV, ldiv) |
	       FIELD_PREP(PCI_GLI_9755_PLL_PDIV, pdiv) |
	       FIELD_PREP(PCI_GLI_9755_PLL_DIR, dir);
	pci_write_config_dword(pdev, PCI_GLI_9755_PLL, pll);
	gl9755_wt_off(pdev);

	/* wait for pll stable */
	mdelay(1);
}

static bool gl9755_ssc_enable(struct pci_dev *pdev)
{
	u32 misc;
	u8 off;

	gl9755_wt_on(pdev);
	pci_read_config_dword(pdev, PCI_GLI_9755_MISC, &misc);
	off = FIELD_GET(PCI_GLI_9755_MISC_SSC_OFF, misc);
	gl9755_wt_off(pdev);

	return !off;
}

static void gl9755_set_ssc(struct pci_dev *pdev, u8 enable, u8 step, u16 ppm)
{
	u32 pll;
	u32 ssc;

	gl9755_wt_on(pdev);
	pci_read_config_dword(pdev, PCI_GLI_9755_PLL, &pll);
	pci_read_config_dword(pdev, PCI_GLI_9755_PLLSSC, &ssc);
	pll &= ~(PCI_GLI_9755_PLLSSC_STEP |
		 PCI_GLI_9755_PLLSSC_EN);
	ssc &= ~PCI_GLI_9755_PLLSSC_PPM;
	pll |= FIELD_PREP(PCI_GLI_9755_PLLSSC_STEP, step) |
	       FIELD_PREP(PCI_GLI_9755_PLLSSC_EN, enable);
	ssc |= FIELD_PREP(PCI_GLI_9755_PLLSSC_PPM, ppm);
	pci_write_config_dword(pdev, PCI_GLI_9755_PLLSSC, ssc);
	pci_write_config_dword(pdev, PCI_GLI_9755_PLL, pll);
	gl9755_wt_off(pdev);
}

static void gl9755_set_ssc_pll_205mhz(struct pci_dev *pdev)
{
	bool enable = gl9755_ssc_enable(pdev);

	/* set pll to 205MHz and ssc */
	gl9755_set_ssc(pdev, enable, 0xF, 0x5A1D);
	gl9755_set_pll(pdev, 0x1, 0x246, 0x0);
}

static void gl9755_set_ssc_pll_100mhz(struct pci_dev *pdev)
{
	bool enable = gl9755_ssc_enable(pdev);

	/* set pll to 100MHz and ssc */
	gl9755_set_ssc(pdev, enable, 0xE, 0x51EC);
	gl9755_set_pll(pdev, 0x1, 0x244, 0x1);
}

static void gl9755_set_ssc_pll_50mhz(struct pci_dev *pdev)
{
	bool enable = gl9755_ssc_enable(pdev);

	/* set pll to 50MHz and ssc */
	gl9755_set_ssc(pdev, enable, 0xE, 0x51EC);
	gl9755_set_pll(pdev, 0x1, 0x244, 0x3);
}

/*
 * SDR104 runs the card with spread spectrum enabled by default (205 MHz on the
 * built-in PLL path, or 200 MHz with DT-configured SSC parameters). Some cards
 * cannot take spread spectrum: every data transfer fails, while the same card
 * works with a plain 200 MHz base clock. Such a card is noticed by tuning that
 * fails with SSC active, or by read/write commands that keep failing there
 * (CRC errors or timeouts, even across a re-tune); the slot then runs SDR104
 * at 200 MHz without SSC until the card leaves the slot.
 */
#define GL9755_SDR104_SSC_CLOCK		205000000
#define GL9755_SDR104_SSC_MAX_ERRS	2
#define GL9755_DT_UNSET			U32_MAX

struct gl9755_tuning {
	u32 dat_drive[4];
	u32 cmd_drive;
	u32 clk_drive;
	u32 clk_drive_sdr50;
	u32 clk_drive_sdr104;
	u32 clk_drive_uhs2;
	u32 uhs1_volt_sel;
	u32 uhs2_volt_sel;
	u32 tx2_delay;
	u32 tx2_delay_uhs;
	u32 tx2_invert;
	u32 rx_delay;
	u32 rx_invert;
	u32 tx1_delay;
	u32 tx1_invert;
	u32 dflt_tx2_delay;
	u32 dflt_tx2_invert;
	u32 dflt_rx_delay;
	u32 dflt_rx_invert;
	u32 dflt_tx1_delay;
	u32 dflt_tx1_invert;
	u32 ssc_enable;
	u32 ssc_step;
	u32 ssc_max_freq_dev;
	u32 uhs2_layer_ver;
	u32 uhs2_disable_decoding;
	u32 uhs2_enable_transition;
	u32 uhs2_dir_count_recv;
	u32 uhs2_dir_count_trans;
	u32 uhs2_rx_sensitivity;
	bool has_driving;
	bool has_delays;
	bool has_ssc;
};

struct gl9755_host {
	unsigned int		sdr104_ssc_errs;	/* failed transfers in a row with SSC */
	bool			sdr104_no_ssc;		/* run SDR104 at 200 MHz without SSC */
	bool			ssc_active;		/* SDR104 currently running with SSC */
	bool			rpm_card_held;		/* runtime PM ref held while slot powered */
	bool			rpm_card_present;	/* PRESENT_STATE snapshot before D3hot */
	struct gl9755_tuning	tuning;
};

static struct gl9755_host *gl9755_priv(struct sdhci_host *host)
{
	return sdhci_pci_priv(sdhci_priv(host));
}

static bool gl9755_dt_read_u32(struct device *dev, struct device_node *np,
			       const char *prop, u32 max_val, u32 *dst)
{
	u32 val;

	if (of_property_read_u32(np, prop, &val))
		return false;

	if (val > max_val) {
		dev_warn(dev, "ignoring out-of-range %s=%u (max %u)\n",
			 prop, val, max_val);
		return false;
	}

	*dst = val;
	return true;
}

static void gl9755_parse_dt(struct sdhci_pci_slot *slot)
{
	struct pci_dev *pdev = slot->chip->pdev;
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct gl9755_tuning *t = &gl9755_priv(slot->host)->tuning;

	t->dat_drive[0] = GL9755_DT_UNSET;
	t->dat_drive[1] = GL9755_DT_UNSET;
	t->dat_drive[2] = GL9755_DT_UNSET;
	t->dat_drive[3] = GL9755_DT_UNSET;
	t->cmd_drive = GL9755_DT_UNSET;
	t->clk_drive = GL9755_DT_UNSET;
	t->clk_drive_sdr50 = GL9755_DT_UNSET;
	t->clk_drive_sdr104 = GL9755_DT_UNSET;
	t->clk_drive_uhs2 = GL9755_DT_UNSET;
	t->uhs1_volt_sel = GL9755_DT_UNSET;
	t->uhs2_volt_sel = GL9755_DT_UNSET;
	t->tx2_delay = GL9755_DT_UNSET;
	t->tx2_delay_uhs = GL9755_DT_UNSET;
	t->tx2_invert = GL9755_DT_UNSET;
	t->rx_delay = GL9755_DT_UNSET;
	t->rx_invert = GL9755_DT_UNSET;
	t->tx1_delay = GL9755_DT_UNSET;
	t->tx1_invert = GL9755_DT_UNSET;
	t->dflt_tx2_delay = GL9755_DT_UNSET;
	t->dflt_tx2_invert = GL9755_DT_UNSET;
	t->dflt_rx_delay = GL9755_DT_UNSET;
	t->dflt_rx_invert = GL9755_DT_UNSET;
	t->dflt_tx1_delay = GL9755_DT_UNSET;
	t->dflt_tx1_invert = GL9755_DT_UNSET;
	t->ssc_enable = GL9755_DT_UNSET;
	t->ssc_step = GL9755_DT_UNSET;
	t->ssc_max_freq_dev = GL9755_DT_UNSET;
	t->uhs2_layer_ver = GL9755_DT_UNSET;
	t->uhs2_disable_decoding = GL9755_DT_UNSET;
	t->uhs2_enable_transition = GL9755_DT_UNSET;
	t->uhs2_dir_count_recv = GL9755_DT_UNSET;
	t->uhs2_dir_count_trans = GL9755_DT_UNSET;
	t->uhs2_rx_sensitivity = GL9755_DT_UNSET;

	if (!np)
		return;

	t->has_driving |= gl9755_dt_read_u32(dev, np, "genesys,dat0-drive-strength",
					     0xf, &t->dat_drive[0]);
	t->has_driving |= gl9755_dt_read_u32(dev, np, "genesys,dat1-drive-strength",
					     0xf, &t->dat_drive[1]);
	t->has_driving |= gl9755_dt_read_u32(dev, np, "genesys,dat2-drive-strength",
					     0xf, &t->dat_drive[2]);
	t->has_driving |= gl9755_dt_read_u32(dev, np, "genesys,dat3-drive-strength",
					     0xf, &t->dat_drive[3]);
	t->has_driving |= gl9755_dt_read_u32(dev, np, "genesys,cmd-drive-strength",
					     0xf, &t->cmd_drive);
	t->has_driving |= gl9755_dt_read_u32(dev, np, "genesys,clk-drive-strength",
					     0xf, &t->clk_drive);
	t->has_driving |= gl9755_dt_read_u32(dev, np, "genesys,clk-drive-strength-sdr50",
					     0xf, &t->clk_drive_sdr50);
	t->has_driving |= gl9755_dt_read_u32(dev, np, "genesys,clk-drive-strength-sdr104",
					     0xf, &t->clk_drive_sdr104);
	t->has_driving |= gl9755_dt_read_u32(dev, np, "genesys,clk-drive-strength-uhs2",
					     0xf, &t->clk_drive_uhs2);
	t->has_driving |= gl9755_dt_read_u32(dev, np, "genesys,uhs1-volt-sel",
					     0x3, &t->uhs1_volt_sel);
	t->has_driving |= gl9755_dt_read_u32(dev, np, "genesys,uhs2-volt-sel",
					     0xf, &t->uhs2_volt_sel);

	t->has_delays |= gl9755_dt_read_u32(dev, np, "genesys,tx2-delay",
					    0x7, &t->tx2_delay);
	t->has_delays |= gl9755_dt_read_u32(dev, np, "genesys,tx2-delay-uhs",
					    0x7, &t->tx2_delay_uhs);
	t->has_delays |= gl9755_dt_read_u32(dev, np, "genesys,tx2-invert",
					    0x1, &t->tx2_invert);
	t->has_delays |= gl9755_dt_read_u32(dev, np, "genesys,rx-delay",
					    0x7, &t->rx_delay);
	t->has_delays |= gl9755_dt_read_u32(dev, np, "genesys,rx-invert",
					    0x1, &t->rx_invert);
	t->has_delays |= gl9755_dt_read_u32(dev, np, "genesys,tx1-delay",
					    0x7, &t->tx1_delay);
	t->has_delays |= gl9755_dt_read_u32(dev, np, "genesys,tx1-invert",
					    0x1, &t->tx1_invert);

	t->has_ssc |= gl9755_dt_read_u32(dev, np, "genesys,ssc-enable",
					 0x1, &t->ssc_enable);
	t->has_ssc |= gl9755_dt_read_u32(dev, np, "genesys,ssc-step",
					 0x1f, &t->ssc_step);
	t->has_ssc |= gl9755_dt_read_u32(dev, np, "genesys,ssc-max-freq-dev",
					 0xffff, &t->ssc_max_freq_dev);

	gl9755_dt_read_u32(dev, np, "genesys,uhs2-layer-ver",
			   0x7, &t->uhs2_layer_ver);
	gl9755_dt_read_u32(dev, np, "genesys,uhs2-disable-decoding",
			   0x1, &t->uhs2_disable_decoding);
	gl9755_dt_read_u32(dev, np, "genesys,uhs2-enable-transition",
			   0x1, &t->uhs2_enable_transition);
	gl9755_dt_read_u32(dev, np, "genesys,uhs2-dir-count-recv",
			   0x3, &t->uhs2_dir_count_recv);
	gl9755_dt_read_u32(dev, np, "genesys,uhs2-dir-count-trans",
			   0x3, &t->uhs2_dir_count_trans);
	gl9755_dt_read_u32(dev, np, "genesys,uhs2-rx-sensitivity",
			   0x7, &t->uhs2_rx_sensitivity);
}

static void gl9755_set_rx_delay(struct sdhci_host *host, u32 rx_delay)
{
	u32 ctrl;
	u32 param;

	ctrl = sdhci_readl(host, SDHCI_GLI_9755_TUNING_CONTROL);
	sdhci_writel(host, ctrl | SDHCI_GLI_9755_TUNING_CONTROL_EN,
		     SDHCI_GLI_9755_TUNING_CONTROL);

	param = sdhci_readl(host, SDHCI_GLI_9755_TUNING_PARAMETERS);
	param &= ~SDHCI_GLI_9755_TUNING_PARAMETERS_RX_DLY;
	param |= FIELD_PREP(SDHCI_GLI_9755_TUNING_PARAMETERS_RX_DLY, rx_delay);
	sdhci_writel(host, param, SDHCI_GLI_9755_TUNING_PARAMETERS);

	sdhci_writel(host, ctrl & ~SDHCI_GLI_9755_TUNING_CONTROL_EN,
		     SDHCI_GLI_9755_TUNING_CONTROL);
}

static void gl9755_apply_driving(struct pci_dev *pdev,
				 const struct gl9755_tuning *t,
				 unsigned char timing)
{
	u32 clk_drive = t->clk_drive;
	u32 val;

	if (!t->has_driving)
		return;

	if (timing == MMC_TIMING_UHS_SDR50 &&
	    t->clk_drive_sdr50 != GL9755_DT_UNSET)
		clk_drive = t->clk_drive_sdr50;
	else if (timing == MMC_TIMING_UHS_SDR104 &&
		 t->clk_drive_sdr104 != GL9755_DT_UNSET)
		clk_drive = t->clk_drive_sdr104;
	else if ((timing == MMC_TIMING_UHS2_SPEED_A ||
		  timing == MMC_TIMING_UHS2_SPEED_A_HD ||
		  timing == MMC_TIMING_UHS2_SPEED_B ||
		  timing == MMC_TIMING_UHS2_SPEED_B_HD) &&
		 t->clk_drive_uhs2 != GL9755_DT_UNSET)
		clk_drive = t->clk_drive_uhs2;

	gl9755_wt_on(pdev);

	pci_read_config_dword(pdev, PCI_GLI_9755_DRIVING, &val);
	if (val != U32_MAX) {
		if (t->dat_drive[0] != GL9755_DT_UNSET) {
			val &= ~PCI_GLI_9755_DRIVING_D0;
			val |= FIELD_PREP(PCI_GLI_9755_DRIVING_D0, t->dat_drive[0]);
		}
		if (t->dat_drive[1] != GL9755_DT_UNSET) {
			val &= ~PCI_GLI_9755_DRIVING_D1;
			val |= FIELD_PREP(PCI_GLI_9755_DRIVING_D1, t->dat_drive[1]);
		}
		if (t->dat_drive[2] != GL9755_DT_UNSET) {
			val &= ~PCI_GLI_9755_DRIVING_D2;
			val |= FIELD_PREP(PCI_GLI_9755_DRIVING_D2, t->dat_drive[2]);
		}
		if (t->dat_drive[3] != GL9755_DT_UNSET) {
			val &= ~PCI_GLI_9755_DRIVING_D3;
			val |= FIELD_PREP(PCI_GLI_9755_DRIVING_D3, t->dat_drive[3]);
		}
		if (t->cmd_drive != GL9755_DT_UNSET) {
			val &= ~PCI_GLI_9755_DRIVING_CMD;
			val |= FIELD_PREP(PCI_GLI_9755_DRIVING_CMD, t->cmd_drive);
		}
		if (clk_drive != GL9755_DT_UNSET) {
			val &= ~PCI_GLI_9755_DRIVING_CLK;
			val |= FIELD_PREP(PCI_GLI_9755_DRIVING_CLK, clk_drive);
		}
		if (t->uhs1_volt_sel != GL9755_DT_UNSET) {
			val &= ~PCI_GLI_9755_UHS1_VOLT_SEL;
			val |= FIELD_PREP(PCI_GLI_9755_UHS1_VOLT_SEL,
					  t->uhs1_volt_sel);
		}
		if (t->uhs2_volt_sel != GL9755_DT_UNSET) {
			val &= ~PCI_GLI_9755_UHS2_VOLT_SEL;
			val |= FIELD_PREP(PCI_GLI_9755_UHS2_VOLT_SEL,
					  t->uhs2_volt_sel);
		}
		pci_write_config_dword(pdev, PCI_GLI_9755_DRIVING, val);
	}

	gl9755_wt_off(pdev);
}

static void gl9755_save_delay_defaults(struct sdhci_host *host)
{
	struct sdhci_pci_slot *slot = sdhci_priv(host);
	struct pci_dev *pdev = slot->chip->pdev;
	struct gl9755_tuning *t = &gl9755_priv(host)->tuning;
	u32 ctrl;
	u32 val;

	if (!t->has_delays)
		return;

	gl9755_wt_on(pdev);

	pci_read_config_dword(pdev, PCI_GLI_9755_PLL, &val);
	if (val != U32_MAX) {
		t->dflt_tx2_delay = FIELD_GET(PCI_GLI_9755_PLL_TX2_DLY, val);
		t->dflt_tx2_invert = FIELD_GET(PCI_GLI_9755_PLL_TX2_INV, val);
	}

	pci_read_config_dword(pdev, PCI_GLI_9755_MISC, &val);
	if (val != U32_MAX) {
		t->dflt_tx1_delay = FIELD_GET(PCI_GLI_9755_MISC_TX1_DLY, val);
		t->dflt_tx1_invert = FIELD_GET(PCI_GLI_9755_MISC_TX1_INV, val);
		t->dflt_rx_invert = FIELD_GET(PCI_GLI_9755_MISC_RX_INV, val);
	}

	gl9755_wt_off(pdev);

	ctrl = sdhci_readl(host, SDHCI_GLI_9755_TUNING_CONTROL);
	sdhci_writel(host, ctrl | SDHCI_GLI_9755_TUNING_CONTROL_EN,
		     SDHCI_GLI_9755_TUNING_CONTROL);
	val = sdhci_readl(host, SDHCI_GLI_9755_TUNING_PARAMETERS);
	sdhci_writel(host, ctrl, SDHCI_GLI_9755_TUNING_CONTROL);
	t->dflt_rx_delay = FIELD_GET(SDHCI_GLI_9755_TUNING_PARAMETERS_RX_DLY,
				     val);
}

static void gl9755_apply_delays(struct sdhci_host *host, unsigned char timing)
{
	struct sdhci_pci_slot *slot = sdhci_priv(host);
	struct pci_dev *pdev = slot->chip->pdev;
	const struct gl9755_tuning *t = &gl9755_priv(host)->tuning;
	u32 tx2_delay = GL9755_DT_UNSET;
	u32 tx2_invert = GL9755_DT_UNSET;
	u32 rx_delay = GL9755_DT_UNSET;
	u32 tx1_delay = GL9755_DT_UNSET;
	u32 tx1_invert = GL9755_DT_UNSET;
	u32 rx_invert = GL9755_DT_UNSET;
	u32 val;

	if (!t->has_delays)
		return;

	if (timing == MMC_TIMING_UHS_SDR104) {
		tx2_delay = t->tx2_delay_uhs != GL9755_DT_UNSET ?
			    t->tx2_delay_uhs : t->tx2_delay;
		tx2_invert = t->tx2_invert;
		rx_delay = t->rx_delay;
		tx1_delay = t->tx1_delay;
		tx1_invert = t->tx1_invert;
		rx_invert = t->rx_invert;
	} else {
		if (t->tx2_delay != GL9755_DT_UNSET ||
		    t->tx2_delay_uhs != GL9755_DT_UNSET)
			tx2_delay = t->dflt_tx2_delay;
		if (t->tx2_invert != GL9755_DT_UNSET)
			tx2_invert = t->dflt_tx2_invert;
		if (t->rx_delay != GL9755_DT_UNSET)
			rx_delay = t->dflt_rx_delay;
		if (t->tx1_delay != GL9755_DT_UNSET)
			tx1_delay = t->dflt_tx1_delay;
		if (t->tx1_invert != GL9755_DT_UNSET)
			tx1_invert = t->dflt_tx1_invert;
		if (t->rx_invert != GL9755_DT_UNSET)
			rx_invert = t->dflt_rx_invert;
	}

	gl9755_wt_on(pdev);

	if (tx2_delay != GL9755_DT_UNSET || tx2_invert != GL9755_DT_UNSET) {
		pci_read_config_dword(pdev, PCI_GLI_9755_PLL, &val);
		if (val != U32_MAX) {
			if (tx2_delay != GL9755_DT_UNSET) {
				val &= ~PCI_GLI_9755_PLL_TX2_DLY;
				val |= FIELD_PREP(PCI_GLI_9755_PLL_TX2_DLY,
						  tx2_delay);
			}
			if (tx2_invert != GL9755_DT_UNSET) {
				val &= ~PCI_GLI_9755_PLL_TX2_INV;
				val |= FIELD_PREP(PCI_GLI_9755_PLL_TX2_INV,
						  tx2_invert);
			}
			pci_write_config_dword(pdev, PCI_GLI_9755_PLL, val);
		}
	}

	if (rx_delay != GL9755_DT_UNSET)
		gl9755_set_rx_delay(host, rx_delay);

	if (tx1_delay != GL9755_DT_UNSET ||
	    tx1_invert != GL9755_DT_UNSET ||
	    rx_invert != GL9755_DT_UNSET) {
		pci_read_config_dword(pdev, PCI_GLI_9755_MISC, &val);
		if (val != U32_MAX) {
			if (tx1_delay != GL9755_DT_UNSET) {
				val &= ~PCI_GLI_9755_MISC_TX1_DLY;
				val |= FIELD_PREP(PCI_GLI_9755_MISC_TX1_DLY,
						  tx1_delay);
			}
			if (tx1_invert != GL9755_DT_UNSET) {
				val &= ~PCI_GLI_9755_MISC_TX1_INV;
				val |= FIELD_PREP(PCI_GLI_9755_MISC_TX1_INV,
						  tx1_invert);
			}
			if (rx_invert != GL9755_DT_UNSET) {
				val &= ~PCI_GLI_9755_MISC_RX_INV;
				val |= FIELD_PREP(PCI_GLI_9755_MISC_RX_INV,
						  rx_invert);
			}
			pci_write_config_dword(pdev, PCI_GLI_9755_MISC, val);
		}
	}

	gl9755_wt_off(pdev);
}

static void gl9755_apply_dt_ssc(struct pci_dev *pdev,
				const struct gl9755_tuning *t,
				bool enable)
{
	u32 pll;
	u32 ssc;

	gl9755_wt_on(pdev);

	if (t->ssc_max_freq_dev != GL9755_DT_UNSET) {
		pci_read_config_dword(pdev, PCI_GLI_9755_PLLSSC, &ssc);
		if (ssc != U32_MAX) {
			ssc &= ~PCI_GLI_9755_PLLSSC_PPM;
			ssc |= FIELD_PREP(PCI_GLI_9755_PLLSSC_PPM,
					  t->ssc_max_freq_dev);
			pci_write_config_dword(pdev, PCI_GLI_9755_PLLSSC, ssc);
		}
	}

	pci_read_config_dword(pdev, PCI_GLI_9755_PLL, &pll);
	if (pll != U32_MAX) {
		if (t->ssc_step != GL9755_DT_UNSET) {
			pll &= ~PCI_GLI_9755_PLLSSC_STEP;
			pll |= FIELD_PREP(PCI_GLI_9755_PLLSSC_STEP, t->ssc_step);
		}
		pll &= ~PCI_GLI_9755_PLLSSC_EN;
		pll |= FIELD_PREP(PCI_GLI_9755_PLLSSC_EN, enable);
		pci_write_config_dword(pdev, PCI_GLI_9755_PLL, pll);
	}

	gl9755_wt_off(pdev);
}

static void gl9755_prepare_tuning(struct sdhci_host *host)
{
	struct sdhci_pci_slot *slot = sdhci_priv(host);
	struct pci_dev *pdev = slot->chip->pdev;
	const struct gl9755_tuning *t = &gl9755_priv(host)->tuning;
	u32 misc;

	if (!t->has_driving && !t->has_delays)
		return;

	gl9755_apply_driving(pdev, t, host->mmc->ios.timing);
	gl9755_apply_delays(host, host->mmc->ios.timing);

	/* Ensure RX clock inversion starts clear unless DT requests otherwise */
	if (t->rx_invert == GL9755_DT_UNSET) {
		gl9755_wt_on(pdev);
		pci_read_config_dword(pdev, PCI_GLI_9755_MISC, &misc);
		if (misc != U32_MAX) {
			misc &= ~PCI_GLI_9755_MISC_RX_INV;
			pci_write_config_dword(pdev, PCI_GLI_9755_MISC, misc);
		}
		gl9755_wt_off(pdev);
	}
}

static bool gl9755_at_ssc_clock(struct sdhci_host *host)
{
	return gl9755_priv(host)->ssc_active;
}

static void gl9755_drop_ssc_clock(struct sdhci_host *host, const char *why)
{
	struct gl9755_host *gl9755 = gl9755_priv(host);

	if (gl9755->sdr104_no_ssc)
		return;

	gl9755->sdr104_no_ssc = true;
	pr_warn("%s: %s with SSC enabled, running SDR104 at 200 MHz without SSC\n",
		mmc_hostname(host->mmc), why);
}

static void sdhci_gl9755_set_clock(struct sdhci_host *host, unsigned int clock)
{
	struct sdhci_pci_slot *slot = sdhci_priv(host);
	struct gl9755_host *gl9755 = sdhci_pci_priv(slot);
	struct mmc_ios *ios = &host->mmc->ios;
	struct pci_dev *pdev;
	u16 clk;

	pdev = slot->chip->pdev;
	host->mmc->actual_clock = 0;
	gl9755->ssc_active = false;

	gl9755_disable_ssc_pll(pdev);
	sdhci_writew(host, 0, SDHCI_CLOCK_CONTROL);

	if (clock == 0)
		return;

	clk = sdhci_calc_clk(host, clock, &host->mmc->actual_clock);
	if (gl9755->tuning.has_ssc) {
		bool enable;

		if (gl9755->tuning.ssc_enable != GL9755_DT_UNSET)
			enable = !!gl9755->tuning.ssc_enable;
		else
			enable = gl9755_ssc_enable(pdev);

		if (ios->timing == MMC_TIMING_UHS_SDR104 &&
		    gl9755->sdr104_no_ssc)
			enable = false;

		gl9755_apply_dt_ssc(pdev, &gl9755->tuning, enable);
		gl9755->ssc_active = enable &&
				     ios->timing == MMC_TIMING_UHS_SDR104;
	} else if (clock == 200000000 && ios->timing == MMC_TIMING_UHS_SDR104) {
		/* Without the PLL setup the base clock gives 200 MHz flat */
		if (!gl9755->sdr104_no_ssc) {
			host->mmc->actual_clock = GL9755_SDR104_SSC_CLOCK;
			gl9755_set_ssc_pll_205mhz(pdev);
			gl9755->ssc_active = true;
		}
	} else if (clock == 100000000) {
		gl9755_set_ssc_pll_100mhz(pdev);
	} else if (clock == 50000000) {
		gl9755_set_ssc_pll_50mhz(pdev);
	}

	sdhci_enable_clk(host, clk);
}

static int gl9755_execute_tuning(struct mmc_host *mmc, u32 opcode)
{
	struct sdhci_host *host = mmc_priv(mmc);
	int err;

	gl9755_prepare_tuning(host);

	/* Move off SSC before tuning if transfer errors asked for it */
	if (gl9755_at_ssc_clock(host) && gl9755_priv(host)->sdr104_no_ssc)
		sdhci_gl9755_set_clock(host, host->clock);

	err = sdhci_execute_tuning(mmc, opcode);
	if (err || !host->tuning_err || !gl9755_at_ssc_clock(host))
		return err;

	/*
	 * Tuning failed with SSC active (no sampling point, or the card did not
	 * answer the tuning command) and sdhci fell back to a fixed sampling
	 * clock, which such a card cannot work with: retry at 200 MHz flat.
	 */
	gl9755_drop_ssc_clock(host, "tuning failed");
	sdhci_gl9755_set_clock(host, host->clock);

	return sdhci_execute_tuning(mmc, opcode);
}

/* A CRC error or a timeout: what a clock the card cannot follow gives */
static bool gl9755_clock_error(int err)
{
	return err == -EILSEQ || err == -ETIMEDOUT;
}

static void gl9755_request_done(struct sdhci_host *host,
				struct mmc_request *mrq)
{
	struct gl9755_host *gl9755 = gl9755_priv(host);
	struct mmc_data *data = mrq->data;

	if (data && !mmc_op_tuning(mrq->cmd->opcode) &&
	    gl9755_at_ssc_clock(host)) {
		if (gl9755_clock_error(mrq->cmd->error) ||
		    gl9755_clock_error(data->error) ||
		    (mrq->sbc && gl9755_clock_error(mrq->sbc->error))) {
			/*
			 * The core re-tunes and retries after a CRC error. If
			 * the next transfer fails too, have the next re-tune
			 * (or card reset) move the card to 200 MHz.
			 */
			if (++gl9755->sdr104_ssc_errs >= GL9755_SDR104_SSC_MAX_ERRS) {
				gl9755_drop_ssc_clock(host, "repeated transfer errors");
				mmc_retune_needed(host->mmc);
			}
		} else if (!mrq->cmd->error && !data->error) {
			gl9755->sdr104_ssc_errs = 0;
		}
	}

	mmc_request_done(host->mmc, mrq);
}

static void gl9755_hw_setting(struct sdhci_pci_slot *slot)
{
	struct pci_dev *pdev = slot->chip->pdev;
	u32 value;

	gl9755_wt_on(pdev);

	pci_read_config_dword(pdev, PCI_GLI_9755_PECONF, &value);
	/*
	 * Apple ARM64 platforms using these chips may have
	 * inverted CD/WP detection.
	 */
	if (of_property_read_bool(pdev->dev.of_node, "cd-inverted"))
		value |= PCI_GLI_9755_INVERT_CD;
	if (of_property_read_bool(pdev->dev.of_node, "wp-inverted"))
		value |= PCI_GLI_9755_INVERT_WP;
	value &= ~PCI_GLI_9755_LFCLK;
	value &= ~PCI_GLI_9755_DMACLK;
	pci_write_config_dword(pdev, PCI_GLI_9755_PECONF, value);

	/* enable short circuit protection */
	pci_read_config_dword(pdev, PCI_GLI_9755_SerDes, &value);
	value &= ~PCI_GLI_9755_SCP_DIS;
	pci_write_config_dword(pdev, PCI_GLI_9755_SerDes, value);

	pci_read_config_dword(pdev, PCI_GLI_9755_CFG2, &value);
	value &= ~PCI_GLI_9755_CFG2_L1DLY;
	/* set ASPM L1 entry delay to 7.9us */
	value |= FIELD_PREP(PCI_GLI_9755_CFG2_L1DLY,
			    GLI_9755_CFG2_L1DLY_VALUE);
	pci_write_config_dword(pdev, PCI_GLI_9755_CFG2, value);

	/* toggle PM state to allow GL9755 to enter ASPM L1.2 */
	pci_set_power_state(pdev, PCI_D3hot);
	pci_set_power_state(pdev, PCI_D0);

	/* mask the replay timer timeout of AER */
	sdhci_gli_mask_replay_timer_timeout(pdev);

	gl9755_wt_off(pdev);
}

static void gl9755_vendor_init(struct sdhci_host *host)
{
	struct sdhci_pci_slot *slot = sdhci_priv(host);
	struct pci_dev *pdev = slot->chip->pdev;
	const struct gl9755_tuning *t = &gl9755_priv(host)->tuning;
	u32 rtl = t->uhs2_disable_decoding != GL9755_DT_UNSET ?
		  t->uhs2_disable_decoding : GLI_9755_PLLSSC_RTL_VALUE;
	u32 trans_pass = t->uhs2_enable_transition != GL9755_DT_UNSET ?
			 t->uhs2_enable_transition : GLI_9755_PLLSSC_TRANS_PASS_VALUE;
	u32 recv = t->uhs2_dir_count_recv != GL9755_DT_UNSET ?
		   t->uhs2_dir_count_recv : GLI_9755_PLLSSC_RECV_VALUE;
	u32 tran = t->uhs2_dir_count_trans != GL9755_DT_UNSET ?
		   t->uhs2_dir_count_trans : GLI_9755_PLLSSC_TRAN_VALUE;
	u32 serdes;
	u32 pllssc;
	u32 uhs2_pll;

	gl9755_wt_on(pdev);

	pci_read_config_dword(pdev, PCI_GLI_9755_SerDes, &serdes);
	serdes &= ~PCI_GLI_9755_UHS2_SERDES_TRAN;
	serdes |= FIELD_PREP(PCI_GLI_9755_UHS2_SERDES_TRAN,
			     GLI_9755_UHS2_SERDES_TRAN_VALUE);
	serdes &= ~PCI_GLI_9755_UHS2_SERDES_RECV;
	serdes |= FIELD_PREP(PCI_GLI_9755_UHS2_SERDES_RECV,
			     GLI_9755_UHS2_SERDES_RECV_VALUE);
	serdes &= ~PCI_GLI_9755_UHS2_SERDES_INTR;
	serdes |= FIELD_PREP(PCI_GLI_9755_UHS2_SERDES_INTR,
			     GLI_9755_UHS2_SERDES_INTR_VALUE);
	serdes &= ~PCI_GLI_9755_UHS2_SERDES_ZC1;
	serdes |= FIELD_PREP(PCI_GLI_9755_UHS2_SERDES_ZC1,
			     GLI_9755_UHS2_SERDES_ZC1_VALUE);
	serdes &= ~PCI_GLI_9755_UHS2_SERDES_ZC2;
	serdes |= FIELD_PREP(PCI_GLI_9755_UHS2_SERDES_ZC2,
			     GLI_9755_UHS2_SERDES_ZC2_DEFAULT);
	if (t->uhs2_rx_sensitivity != GL9755_DT_UNSET) {
		serdes &= ~PCI_GLI_9755_UHS2_SERDES_RX_SENS;
		serdes |= FIELD_PREP(PCI_GLI_9755_UHS2_SERDES_RX_SENS,
				     t->uhs2_rx_sensitivity);
	}
	pci_write_config_dword(pdev, PCI_GLI_9755_SerDes, serdes);

	pci_read_config_dword(pdev, PCI_GLI_9755_UHS2_PLL, &uhs2_pll);
	uhs2_pll &= ~PCI_GLI_9755_UHS2_PLL_SSC;
	uhs2_pll |= FIELD_PREP(PCI_GLI_9755_UHS2_PLL_SSC,
			  GLI_9755_UHS2_PLL_SSC_VALUE);
	uhs2_pll &= ~PCI_GLI_9755_UHS2_PLL_DELAY;
	uhs2_pll |= FIELD_PREP(PCI_GLI_9755_UHS2_PLL_DELAY,
			  GLI_9755_UHS2_PLL_DELAY_VALUE);
	uhs2_pll &= ~PCI_GLI_9755_UHS2_PLL_PDRST;
	uhs2_pll |= FIELD_PREP(PCI_GLI_9755_UHS2_PLL_PDRST,
			  GLI_9755_UHS2_PLL_PDRST_VALUE);
	pci_write_config_dword(pdev, PCI_GLI_9755_UHS2_PLL, uhs2_pll);

	pci_read_config_dword(pdev, PCI_GLI_9755_PLLSSC, &pllssc);
	if (t->uhs2_layer_ver != GL9755_DT_UNSET) {
		pllssc &= ~PCI_GLI_9755_PLLSSC_LAYER_VER_MASK;
		pllssc |= FIELD_PREP(PCI_GLI_9755_PLLSSC_LAYER_VER,
				     t->uhs2_layer_ver);
	}
	pllssc &= ~PCI_GLI_9755_PLLSSC_RTL;
	pllssc |= FIELD_PREP(PCI_GLI_9755_PLLSSC_RTL, rtl);
	pllssc &= ~PCI_GLI_9755_PLLSSC_TRANS_PASS;
	pllssc |= FIELD_PREP(PCI_GLI_9755_PLLSSC_TRANS_PASS, trans_pass);
	pllssc &= ~PCI_GLI_9755_PLLSSC_RECV;
	pllssc |= FIELD_PREP(PCI_GLI_9755_PLLSSC_RECV, recv);
	pllssc &= ~PCI_GLI_9755_PLLSSC_TRAN;
	pllssc |= FIELD_PREP(PCI_GLI_9755_PLLSSC_TRAN, tran);
	pci_write_config_dword(pdev, PCI_GLI_9755_PLLSSC, pllssc);

	gl9755_wt_off(pdev);

	if (t->has_ssc) {
		bool enable = t->ssc_enable != GL9755_DT_UNSET ?
			      !!t->ssc_enable : gl9755_ssc_enable(pdev);

		if (host->mmc->ios.timing == MMC_TIMING_UHS_SDR104 &&
		    gl9755_priv(host)->sdr104_no_ssc)
			enable = false;

		gl9755_apply_dt_ssc(pdev, t, enable);
	}

	gl9755_apply_driving(pdev, t, host->mmc->ios.timing);
	gl9755_apply_delays(host, host->mmc->ios.timing);
}

static void sdhci_gli_pre_detect_init(struct sdhci_host *host)
{
	/* Need more time on UHS2 detect flow */
	sdhci_writeb(host, 0xA7, SDHCI_UHS2_TIMER_CTRL);
}

static void gl9755_uhs2_pre_detect_init(struct sdhci_host *host)
{
	struct sdhci_pci_slot *slot = sdhci_priv(host);

	sdhci_gli_pre_detect_init(host);
	gl9755_apply_driving(slot->chip->pdev, &gl9755_priv(host)->tuning,
			     MMC_TIMING_UHS2_SPEED_A);
}

static void sdhci_gl9755_set_uhs_signaling(struct sdhci_host *host,
					   unsigned int timing)
{
	struct sdhci_pci_slot *slot = sdhci_priv(host);

	sdhci_set_uhs_signaling(host, timing);
	gl9755_apply_driving(slot->chip->pdev, &gl9755_priv(host)->tuning,
			     timing);
	gl9755_apply_delays(host, timing);
}

static void sdhci_gli_overcurrent_event_enable(struct sdhci_host *host, bool enable)
{
	u32 mask;

	mask = sdhci_readl(host, SDHCI_SIGNAL_ENABLE);
	if (enable)
		mask |= SDHCI_INT_BUS_POWER;
	else
		mask &= ~SDHCI_INT_BUS_POWER;

	sdhci_writel(host, mask, SDHCI_SIGNAL_ENABLE);

	mask = sdhci_readl(host, SDHCI_INT_ENABLE);
	if (enable)
		mask |= SDHCI_INT_BUS_POWER;
	else
		mask &= ~SDHCI_INT_BUS_POWER;

	sdhci_writel(host, mask, SDHCI_INT_ENABLE);
}

static void gl9755_rpm_bus_on(struct sdhci_host *host)
{
	struct sdhci_pci_slot *slot = sdhci_priv(host);
	struct gl9755_host *gl9755 = gl9755_priv(host);

	if (!slot->chip->allow_runtime_pm || gl9755->rpm_card_held)
		return;
	gl9755->rpm_card_held = true;
	pm_runtime_get_noresume(&slot->chip->pdev->dev);
}

static void gl9755_rpm_bus_off(struct sdhci_host *host)
{
	struct sdhci_pci_slot *slot = sdhci_priv(host);
	struct gl9755_host *gl9755 = gl9755_priv(host);

	if (!gl9755->rpm_card_held)
		return;
	gl9755->rpm_card_held = false;
	pm_runtime_put_noidle(&slot->chip->pdev->dev);
}

static void gl9755_set_power(struct sdhci_host *host, unsigned char mode,
			     unsigned short vdd)
{
	struct gl9755_host *gl9755 = gl9755_priv(host);
	bool uhs2 = mmc_card_uhs2(host->mmc);
	u8 prev_pwr = host->pwr;
	u8 pwr = 0;

	/*
	 * Power off with no card attached: the card left, so the next one
	 * starts at the default clock again. Power cycles of an attached card
	 * (reset, suspend) keep what was learned about it.
	 */
	if (mode == MMC_POWER_OFF && !host->mmc->card) {
		gl9755->sdr104_no_ssc = false;
		gl9755->sdr104_ssc_errs = 0;
	}

	if (mode != MMC_POWER_OFF) {
		pwr = sdhci_get_vdd_value(vdd);
		if (!pwr)
			WARN(1, "%s: Invalid vdd %#x\n", mmc_hostname(host->mmc), vdd);
		if (uhs2)
			pwr |= SDHCI_VDD2_POWER_180;
	}

	if (host->pwr == pwr)
		return;

	host->pwr = pwr;

	if (pwr == 0) {
		sdhci_gli_overcurrent_event_enable(host, false);
		sdhci_writeb(host, 0, SDHCI_POWER_CONTROL);
		/*
		 * After a failed UHS-II detection attempt, let VDD1/VDD2
		 * discharge before legacy SD initialisation powers the card
		 * back up immediately.
		 */
		if (prev_pwr & SDHCI_VDD2_POWER_180)
			msleep(150);
		gl9755_rpm_bus_off(host);
	} else {
		/*
		 * Keep the controller in D0 while slot power is on so runtime
		 * suspend/resume neither power-cycles an initialized card nor
		 * tears down an active UHS-II PHY link.
		 */
		gl9755_rpm_bus_on(host);
		sdhci_gli_overcurrent_event_enable(host, false);
		sdhci_writeb(host, 0, SDHCI_POWER_CONTROL);

		if (uhs2) {
			pwr |= SDHCI_POWER_ON | SDHCI_VDD2_POWER_ON;

			sdhci_writeb(host, pwr & 0xf, SDHCI_POWER_CONTROL);
			/* wait VDD1 stable before enabling VDD2 */
			usleep_range(15000, 16000);
			sdhci_writeb(host, pwr, SDHCI_POWER_CONTROL);
			/* wait VDD2 stable for UHS-II PHY detect */
			msleep(100);
		} else {
			pwr |= SDHCI_POWER_ON;
			sdhci_writeb(host, pwr, SDHCI_POWER_CONTROL);
			/* wait stable */
			usleep_range(5000, 6000);
		}
		sdhci_gli_overcurrent_event_enable(host, true);
	}
}

static bool sdhci_wait_clock_stable(struct sdhci_host *host)
{
	u16 clk = 0;

	if (read_poll_timeout_atomic(sdhci_readw, clk, (clk & SDHCI_CLOCK_INT_STABLE),
				     10, 20000, false, host, SDHCI_CLOCK_CONTROL)) {
		pr_err("%s: Internal clock never stabilised.\n", mmc_hostname(host->mmc));
		sdhci_dumpregs(host);
		return false;
	}
	return true;
}

static void sdhci_gli_enable_internal_clock(struct sdhci_host *host)
{
	u16 ctrl2;

	ctrl2 = sdhci_readw(host, SDHCI_HOST_CONTROL2);

	sdhci_writew(host, SDHCI_CLOCK_INT_EN, SDHCI_CLOCK_CONTROL);

	if (!((ctrl2 & SDHCI_CTRL_V4_MODE) &&
	      (ctrl2 & SDHCI_CTRL_UHS2_ENABLE))) {
		sdhci_wait_clock_stable(host);
		sdhci_writew(host, SDHCI_CTRL_V4_MODE, SDHCI_HOST_CONTROL2);
	}
}

static int sdhci_gli_wait_software_reset_done(struct sdhci_host *host, u8 mask)
{
	u8 rst;

	/* hw clears the bit when it's done */
	if (read_poll_timeout_atomic(sdhci_readb, rst, !(rst & mask),
				     10, 100000, false, host, SDHCI_SOFTWARE_RESET)) {
		pr_err("%s: Reset 0x%x never completed.\n", mmc_hostname(host->mmc), (int)mask);
		sdhci_dumpregs(host);
		/* manual clear */
		sdhci_writeb(host, 0, SDHCI_SOFTWARE_RESET);
		return -ETIMEDOUT;
	}

	return 0;
}

static void sdhci_gli_uhs2_reset_sd_tran(struct sdhci_host *host)
{
	/* do this on UHS2 mode */
	if (host->mmc->uhs2_sd_tran) {
		sdhci_uhs2_reset(host, SDHCI_UHS2_SW_RESET_SD);
		sdhci_writel(host, host->ier, SDHCI_INT_ENABLE);
		sdhci_writel(host, host->ier, SDHCI_SIGNAL_ENABLE);
		sdhci_uhs2_clear_set_irqs(host,
					  SDHCI_INT_ALL_MASK,
					  SDHCI_UHS2_INT_ERROR_MASK);
	}
}

static void gl9755_reset_all_pulse(struct pci_dev *pdev)
{
	u32 val;

	gl9755_wt_on(pdev);

	pci_read_config_dword(pdev, PCI_GLI_9755_DRIVING, &val);
	if (val != U32_MAX) {
		pci_write_config_dword(pdev, PCI_GLI_9755_DRIVING,
				       val | PCI_GLI_9755_ALL_RST);
		mdelay(1);
		pci_write_config_dword(pdev, PCI_GLI_9755_DRIVING,
				       val & ~PCI_GLI_9755_ALL_RST);

		pci_read_config_dword(pdev, PCI_GLI_9755_PLL, &val);
		if (val != U32_MAX) {
			val |= PCI_GLI_9755_PLL_RST_11 | PCI_GLI_9755_PLL_RST_30;
			pci_write_config_dword(pdev, PCI_GLI_9755_PLL, val);
		}
	}

	gl9755_wt_off(pdev);
}

static void sdhci_gl9755_reset(struct sdhci_host *host, u8 mask)
{
	struct sdhci_pci_slot *slot = sdhci_priv(host);

	/* need internal clock */
	if (mask & SDHCI_RESET_ALL)
		sdhci_gli_enable_internal_clock(host);

	sdhci_writeb(host, mask, SDHCI_SOFTWARE_RESET);

	/* reset sd-tran on UHS2 mode if need to reset cmd/data */
	if ((mask & SDHCI_RESET_CMD) | (mask & SDHCI_RESET_DATA))
		sdhci_gli_uhs2_reset_sd_tran(host);

	if (mask & SDHCI_RESET_ALL) {
		host->clock = 0;
		gl9755_priv(host)->ssc_active = false;
		/* Reset-all turns off SD bus power. */
		gl9755_rpm_bus_off(host);
	}

	sdhci_gli_wait_software_reset_done(host, mask);

	if (mask & SDHCI_RESET_ALL) {
		gl9755_reset_all_pulse(slot->chip->pdev);
		gl9755_apply_driving(slot->chip->pdev,
				     &gl9755_priv(host)->tuning,
				     host->mmc->ios.timing);
		gl9755_apply_delays(host, host->mmc->ios.timing);
	}
}

static inline void gl9767_vhs_read(struct pci_dev *pdev)
{
	u32 vhs_enable;
	u32 vhs_value;

	pci_read_config_dword(pdev, PCIE_GLI_9767_VHS, &vhs_value);
	vhs_enable = FIELD_GET(GLI_9767_VHS_REV, vhs_value);

	if (vhs_enable == GLI_9767_VHS_REV_R)
		return;

	vhs_value &= ~GLI_9767_VHS_REV;
	vhs_value |= FIELD_PREP(GLI_9767_VHS_REV, GLI_9767_VHS_REV_R);

	pci_write_config_dword(pdev, PCIE_GLI_9767_VHS, vhs_value);
}

static inline void gl9767_vhs_write(struct pci_dev *pdev)
{
	u32 vhs_enable;
	u32 vhs_value;

	pci_read_config_dword(pdev, PCIE_GLI_9767_VHS, &vhs_value);
	vhs_enable = FIELD_GET(GLI_9767_VHS_REV, vhs_value);

	if (vhs_enable == GLI_9767_VHS_REV_W)
		return;

	vhs_value &= ~GLI_9767_VHS_REV;
	vhs_value |= FIELD_PREP(GLI_9767_VHS_REV, GLI_9767_VHS_REV_W);

	pci_write_config_dword(pdev, PCIE_GLI_9767_VHS, vhs_value);
}

static bool gl9767_ssc_enable(struct pci_dev *pdev)
{
	u32 value;
	u8 enable;

	gl9767_vhs_write(pdev);

	pci_read_config_dword(pdev, PCIE_GLI_9767_COM_MAILBOX, &value);
	enable = FIELD_GET(PCIE_GLI_9767_COM_MAILBOX_SSC_EN, value);

	gl9767_vhs_read(pdev);

	return enable;
}

static void gl9767_set_ssc(struct pci_dev *pdev, u8 enable, u8 step, u16 ppm)
{
	u32 pll;
	u32 ssc;

	gl9767_vhs_write(pdev);

	pci_read_config_dword(pdev, PCIE_GLI_9767_SD_PLL_CTL, &pll);
	pci_read_config_dword(pdev, PCIE_GLI_9767_SD_PLL_CTL2, &ssc);
	pll &= ~(PCIE_GLI_9767_SD_PLL_CTL_SSC_STEP_SETTING |
		 PCIE_GLI_9767_SD_PLL_CTL_SSC_EN);
	ssc &= ~PCIE_GLI_9767_SD_PLL_CTL2_PLLSSC_PPM;
	pll |= FIELD_PREP(PCIE_GLI_9767_SD_PLL_CTL_SSC_STEP_SETTING, step) |
	       FIELD_PREP(PCIE_GLI_9767_SD_PLL_CTL_SSC_EN, enable);
	ssc |= FIELD_PREP(PCIE_GLI_9767_SD_PLL_CTL2_PLLSSC_PPM, ppm);
	pci_write_config_dword(pdev, PCIE_GLI_9767_SD_PLL_CTL2, ssc);
	pci_write_config_dword(pdev, PCIE_GLI_9767_SD_PLL_CTL, pll);

	gl9767_vhs_read(pdev);
}

static void gl9767_set_pll(struct pci_dev *pdev, u8 dir, u16 ldiv, u8 pdiv)
{
	u32 pll;

	gl9767_vhs_write(pdev);

	pci_read_config_dword(pdev, PCIE_GLI_9767_SD_PLL_CTL, &pll);
	pll &= ~(PCIE_GLI_9767_SD_PLL_CTL_PLL_LDIV |
		 PCIE_GLI_9767_SD_PLL_CTL_PLL_PDIV |
		 PCIE_GLI_9767_SD_PLL_CTL_PLL_DIR_EN);
	pll |= FIELD_PREP(PCIE_GLI_9767_SD_PLL_CTL_PLL_LDIV, ldiv) |
	       FIELD_PREP(PCIE_GLI_9767_SD_PLL_CTL_PLL_PDIV, pdiv) |
	       FIELD_PREP(PCIE_GLI_9767_SD_PLL_CTL_PLL_DIR_EN, dir);
	pci_write_config_dword(pdev, PCIE_GLI_9767_SD_PLL_CTL, pll);

	gl9767_vhs_read(pdev);

	/* wait for pll stable */
	usleep_range(1000, 1100);
}

static void gl9767_set_ssc_pll_205mhz(struct pci_dev *pdev)
{
	bool enable = gl9767_ssc_enable(pdev);

	/* set pll to 205MHz and ssc */
	gl9767_set_ssc(pdev, enable, 0x1F, 0xF5C3);
	gl9767_set_pll(pdev, 0x1, 0x246, 0x0);
}

static void gl9767_disable_ssc_pll(struct pci_dev *pdev)
{
	u32 pll;

	gl9767_vhs_write(pdev);

	pci_read_config_dword(pdev, PCIE_GLI_9767_SD_PLL_CTL, &pll);
	pll &= ~(PCIE_GLI_9767_SD_PLL_CTL_PLL_DIR_EN | PCIE_GLI_9767_SD_PLL_CTL_SSC_EN);
	pci_write_config_dword(pdev, PCIE_GLI_9767_SD_PLL_CTL, pll);

	gl9767_vhs_read(pdev);
}

static void gl9767_set_low_power_negotiation(struct pci_dev *pdev, bool enable)
{
	u32 value;

	gl9767_vhs_write(pdev);

	pci_read_config_dword(pdev, PCIE_GLI_9767_CFG, &value);
	if (enable)
		value &= ~PCIE_GLI_9767_CFG_LOW_PWR_OFF;
	else
		value |= PCIE_GLI_9767_CFG_LOW_PWR_OFF;
	pci_write_config_dword(pdev, PCIE_GLI_9767_CFG, value);

	gl9767_vhs_read(pdev);
}

static u32 gl9767_read_uhs2_sts(struct pci_dev *pdev)
{
	u32 value;

	pci_read_config_dword(pdev, PCIE_GLI_9767_UHS2_STS, &value);

	return value;
}

static void sdhci_gl9767_uhs2_wait_wakeup(struct sdhci_host *host)
{
	struct sdhci_pci_slot *slot = sdhci_priv(host);
	struct pci_dev *pdev = slot->chip->pdev;
	u32 value;

	if (read_poll_timeout(gl9767_read_uhs2_sts, value,
			      !(value & PCIE_GLI_9767_UHS2_STS_WAKEUP_ACTIVATE),
			      20, 10000, false, pdev))
		pr_warn("%s: UHS-II wakeup did not complete.\n", mmc_hostname(host->mmc));
}

static void sdhci_gl9767_uhs2_phy_reset(struct sdhci_host *host, bool assert)
{
	struct sdhci_pci_slot *slot = sdhci_priv(host);
	struct pci_dev *pdev = slot->chip->pdev;
	u32 value, set, clr;

	if (assert) {
		/* Assert reset, set RESETN and clean RESETN_VALUE */
		set = PCIE_GLI_9767_UHS2_CTL2_FORCE_PHY_RESETN;
		clr = PCIE_GLI_9767_UHS2_CTL2_FORCE_RESETN_VALUE;
	} else {
		/* De-assert reset, clean RESETN and set RESETN_VALUE */
		set = PCIE_GLI_9767_UHS2_CTL2_FORCE_RESETN_VALUE;
		clr = PCIE_GLI_9767_UHS2_CTL2_FORCE_PHY_RESETN;
	}

	gl9767_vhs_write(pdev);
	pci_read_config_dword(pdev, PCIE_GLI_9767_UHS2_CTL2, &value);
	value |= set;
	pci_write_config_dword(pdev, PCIE_GLI_9767_UHS2_CTL2, value);
	value &= ~clr;
	pci_write_config_dword(pdev, PCIE_GLI_9767_UHS2_CTL2, value);
	gl9767_vhs_read(pdev);
}

static void __gl9767_uhs2_set_power(struct sdhci_host *host, unsigned char mode, unsigned short vdd)
{
	u8 pwr = 0;

	if (mode != MMC_POWER_OFF) {
		pwr = sdhci_get_vdd_value(vdd);
		if (!pwr)
			WARN(1, "%s: Invalid vdd %#x\n",
			     mmc_hostname(host->mmc), vdd);
		pwr |= SDHCI_VDD2_POWER_180;
	}

	if (host->pwr == pwr)
		return;

	host->pwr = pwr;

	if (pwr == 0) {
		sdhci_writeb(host, 0, SDHCI_POWER_CONTROL);
	} else {
		sdhci_writeb(host, 0, SDHCI_POWER_CONTROL);

		pwr |= SDHCI_POWER_ON;
		sdhci_writeb(host, pwr & 0xf, SDHCI_POWER_CONTROL);
		usleep_range(5000, 6250);

		/* Assert reset */
		sdhci_gl9767_uhs2_phy_reset(host, true);
		pwr |= SDHCI_VDD2_POWER_ON;
		sdhci_writeb(host, pwr, SDHCI_POWER_CONTROL);
		usleep_range(5000, 6250);
	}
}

static void sdhci_gl9767_set_clock(struct sdhci_host *host, unsigned int clock)
{
	struct sdhci_pci_slot *slot = sdhci_priv(host);
	struct mmc_ios *ios = &host->mmc->ios;
	struct pci_dev *pdev;
	u16 clk;

	pdev = slot->chip->pdev;
	host->mmc->actual_clock = 0;

	gl9767_set_low_power_negotiation(pdev, false);
	gl9767_disable_ssc_pll(pdev);
	sdhci_writew(host, 0, SDHCI_CLOCK_CONTROL);

	if (clock == 0) {
		gl9767_set_low_power_negotiation(pdev, true);
		return;
	}

	clk = sdhci_calc_clk(host, clock, &host->mmc->actual_clock);
	if (clock == 200000000 && ios->timing == MMC_TIMING_UHS_SDR104) {
		host->mmc->actual_clock = 205000000;
		gl9767_set_ssc_pll_205mhz(pdev);
	}

	sdhci_enable_clk(host, clk);

	if (mmc_card_uhs2(host->mmc)) {
		/* De-assert reset */
		sdhci_gl9767_uhs2_phy_reset(host, false);
		/* Low power negotiation during UHS-II wakeup makes MMIO read all-ones */
		sdhci_gl9767_uhs2_wait_wakeup(host);
	}

	gl9767_set_low_power_negotiation(pdev, true);
}

static void sdhci_gl9767_set_card_detect_debounce_time(struct sdhci_host *host)
{
	u32 value;

	value = sdhci_readl(host, SDHCI_GLI_9767_SD_HOST_OPERATION_CTL);
	value &= ~(SDHCI_GLI_9767_SD_HOST_OPERATION_CTL_DEBOUNCE |
		   SDHCI_GLI_9767_SD_HOST_OPERATION_CTL_DEBOUNCE_SCALE);
	if (sdhci_readl(host, SDHCI_PRESENT_STATE) & SDHCI_CARD_PRESENT)
		value |= FIELD_PREP(SDHCI_GLI_9767_SD_HOST_OPERATION_CTL_DEBOUNCE,
				    SDHCI_GLI_9767_SD_HOST_OPERATION_CTL_DEBOUNCE_PLUG_IN_VALUE) |
			 FIELD_PREP(SDHCI_GLI_9767_SD_HOST_OPERATION_CTL_DEBOUNCE_SCALE,
				    SDHCI_GLI_9767_SD_HOST_OPERATION_CTL_DEBOUNCE_SCALE_1MS);
	else
		value |= FIELD_PREP(SDHCI_GLI_9767_SD_HOST_OPERATION_CTL_DEBOUNCE,
				    SDHCI_GLI_9767_SD_HOST_OPERATION_CTL_DEBOUNCE_PLUG_OUT_VALUE) |
			 FIELD_PREP(SDHCI_GLI_9767_SD_HOST_OPERATION_CTL_DEBOUNCE_SCALE,
				    SDHCI_GLI_9767_SD_HOST_OPERATION_CTL_DEBOUNCE_SCALE_10MS);
	sdhci_writel(host, value, SDHCI_GLI_9767_SD_HOST_OPERATION_CTL);
}

static void sdhci_gl9767_card_event(struct sdhci_host *host)
{
	sdhci_gl9767_set_card_detect_debounce_time(host);
}

static void gli_set_9767(struct sdhci_host *host)
{
	u32 value;

	value = sdhci_readl(host, SDHCI_GLI_9767_GM_BURST_SIZE);
	value &= ~SDHCI_GLI_9767_GM_BURST_SIZE_AXI_ALWAYS_SET;
	sdhci_writel(host, value, SDHCI_GLI_9767_GM_BURST_SIZE);

	value = sdhci_readl(host, SDHCI_GLI_9767_SD_HOST_OPERATION_CTL);
	value &= ~SDHCI_GLI_9767_SD_HOST_OPERATION_CTL_CMD_CONFLICT_CHECK;
	sdhci_writel(host, value, SDHCI_GLI_9767_SD_HOST_OPERATION_CTL);

	sdhci_gl9767_set_card_detect_debounce_time(host);
}

static void gl9767_hw_setting(struct sdhci_pci_slot *slot)
{
	struct pci_dev *pdev = slot->chip->pdev;
	u32 value;

	gl9767_vhs_write(pdev);

	pci_read_config_dword(pdev, PCIE_GLI_9767_PWR_MACRO_CTL, &value);
	value &= ~(PCIE_GLI_9767_PWR_MACRO_CTL_LOW_VOLTAGE |
		   PCIE_GLI_9767_PWR_MACRO_CTL_LD0_LOW_OUTPUT_VOLTAGE |
		   PCIE_GLI_9767_PWR_MACRO_CTL_RCLK_AMPLITUDE_CTL);

	value |= PCIE_GLI_9767_PWR_MACRO_CTL_LOW_VOLTAGE |
		 FIELD_PREP(PCIE_GLI_9767_PWR_MACRO_CTL_LD0_LOW_OUTPUT_VOLTAGE,
			    PCIE_GLI_9767_PWR_MACRO_CTL_LD0_LOW_OUTPUT_VOLTAGE_VALUE) |
		 FIELD_PREP(PCIE_GLI_9767_PWR_MACRO_CTL_RCLK_AMPLITUDE_CTL,
			    PCIE_GLI_9767_PWR_MACRO_CTL_RCLK_AMPLITUDE_CTL_VALUE);
	pci_write_config_dword(pdev, PCIE_GLI_9767_PWR_MACRO_CTL, value);

	pci_read_config_dword(pdev, PCIE_GLI_9767_SCR, &value);
	value &= ~(PCIE_GLI_9767_SCR_SYSTEM_CLK_SELECT_MODE0 |
		   PCIE_GLI_9767_SCR_SYSTEM_CLK_SELECT_MODE1 |
		   PCIE_GLI_9767_SCR_CFG_RST_DATA_LINK_DOWN);

	value |= PCIE_GLI_9767_SCR_AUTO_AXI_W_BURST |
		 PCIE_GLI_9767_SCR_AUTO_AXI_R_BURST |
		 PCIE_GLI_9767_SCR_AXI_REQ |
		 PCIE_GLI_9767_SCR_CARD_DET_PWR_SAVING_EN |
		 PCIE_GLI_9767_SCR_CORE_PWR_D3_OFF;
	pci_write_config_dword(pdev, PCIE_GLI_9767_SCR, value);

	gl9767_vhs_read(pdev);
}

static void sdhci_gl9767_reset(struct sdhci_host *host, u8 mask)
{
	struct sdhci_pci_slot *slot = sdhci_priv(host);
	struct pci_dev *pdev = slot->chip->pdev;
	u32 value;

	/* need internal clock */
	if (mask & SDHCI_RESET_ALL) {
		sdhci_gli_enable_internal_clock(host);

		gl9767_vhs_write(pdev);

		pci_read_config_dword(pdev, PCIE_GLI_9767_RESET_REG, &value);
		value &= ~PCIE_GLI_9767_RESET_REG_SD_HOST_SW_RESET;
		pci_write_config_dword(pdev, PCIE_GLI_9767_RESET_REG, value);

		if (read_poll_timeout_atomic(pci_read_config_dword, value,
					     !(value & PCIE_GLI_9767_RESET_REG_SD_HOST_SW_RESET),
					     1, 5, true, pdev, PCIE_GLI_9767_RESET_REG, &value)) {
			pr_warn("%s: %s: Reset SDHC AHB and TL-AMBA failure.\n",
				__func__, mmc_hostname(host->mmc));
			gl9767_vhs_read(pdev);
			return;
		}
		gl9767_vhs_read(pdev);
	}

	if (mmc_card_uhs2(host->mmc)) {
		if (mask & (SDHCI_RESET_CMD | SDHCI_RESET_DATA)) {
			sdhci_writeb(host, mask, SDHCI_SOFTWARE_RESET);
			sdhci_gli_uhs2_reset_sd_tran(host);
			sdhci_gli_wait_software_reset_done(host, mask);
		} else {
			sdhci_uhs2_reset(host, mask);
		}
	} else {
		sdhci_reset(host, mask);
	}

	gli_set_9767(host);
}

static int gl9767_init_sd_express(struct mmc_host *mmc, struct mmc_ios *ios)
{
	struct sdhci_host *host = mmc_priv(mmc);
	struct sdhci_pci_slot *slot = sdhci_priv(host);
	struct pci_dev *pdev;
	u32 value;
	int i;

	pdev = slot->chip->pdev;

	if (mmc->ops->get_ro(mmc)) {
		mmc->ios.timing &= ~(MMC_TIMING_SD_EXP | MMC_TIMING_SD_EXP_1_2V);
		return 0;
	}

	gl9767_vhs_write(pdev);

	pci_read_config_dword(pdev, PCIE_GLI_9767_COMBO_MUX_CTL, &value);
	value &= ~(PCIE_GLI_9767_COMBO_MUX_CTL_RST_EN | PCIE_GLI_9767_COMBO_MUX_CTL_WAIT_PERST_EN);
	pci_write_config_dword(pdev, PCIE_GLI_9767_COMBO_MUX_CTL, value);

	pci_read_config_dword(pdev, PCIE_GLI_9767_SD_DATA_MULTI_CTL, &value);
	value &= ~PCIE_GLI_9767_SD_DATA_MULTI_CTL_DISCONNECT_TIME;
	value |= FIELD_PREP(PCIE_GLI_9767_SD_DATA_MULTI_CTL_DISCONNECT_TIME,
			    PCIE_GLI_9767_SD_DATA_MULTI_CTL_DISCONNECT_TIME_VALUE);
	pci_write_config_dword(pdev, PCIE_GLI_9767_SD_DATA_MULTI_CTL, value);

	pci_read_config_dword(pdev, PCIE_GLI_9767_NORMAL_ERR_INT_STATUS_REG2, &value);
	value |= PCIE_GLI_9767_NORMAL_ERR_INT_STATUS_REG2_SDEI_COMPLETE;
	pci_write_config_dword(pdev, PCIE_GLI_9767_NORMAL_ERR_INT_STATUS_REG2, value);

	pci_read_config_dword(pdev, PCIE_GLI_9767_NORMAL_ERR_INT_STATUS_EN_REG2, &value);
	value |= PCIE_GLI_9767_NORMAL_ERR_INT_STATUS_EN_REG2_SDEI_COMPLETE_STATUS_EN;
	pci_write_config_dword(pdev, PCIE_GLI_9767_NORMAL_ERR_INT_STATUS_EN_REG2, value);

	pci_read_config_dword(pdev, PCIE_GLI_9767_NORMAL_ERR_INT_SIGNAL_EN_REG2, &value);
	value |= PCIE_GLI_9767_NORMAL_ERR_INT_SIGNAL_EN_REG2_SDEI_COMPLETE_SIGNAL_EN;
	pci_write_config_dword(pdev, PCIE_GLI_9767_NORMAL_ERR_INT_SIGNAL_EN_REG2, value);

	pci_read_config_dword(pdev, PCIE_GLI_9767_CFG, &value);
	value |= PCIE_GLI_9767_CFG_LOW_PWR_OFF;
	pci_write_config_dword(pdev, PCIE_GLI_9767_CFG, value);

	value = sdhci_readw(host, SDHCI_CLOCK_CONTROL);
	value &= ~(SDHCI_CLOCK_CARD_EN | SDHCI_CLOCK_PLL_EN);
	sdhci_writew(host, value, SDHCI_CLOCK_CONTROL);

	value = sdhci_readb(host, SDHCI_POWER_CONTROL);
	value |= (SDHCI_VDD2_POWER_180 | SDHCI_VDD2_POWER_ON);
	sdhci_writeb(host, value, SDHCI_POWER_CONTROL);

	pci_read_config_dword(pdev, PCIE_GLI_9767_SD_EXPRESS_CTL, &value);
	value |= PCIE_GLI_9767_SD_EXPRESS_CTL_SDEI_EXE;
	pci_write_config_dword(pdev, PCIE_GLI_9767_SD_EXPRESS_CTL, value);

	for (i = 0; i < 2; i++) {
		usleep_range(10000, 10100);
		pci_read_config_dword(pdev, PCIE_GLI_9767_NORMAL_ERR_INT_STATUS_REG2, &value);
		if (value & PCIE_GLI_9767_NORMAL_ERR_INT_STATUS_REG2_SDEI_COMPLETE) {
			pci_write_config_dword(pdev, PCIE_GLI_9767_NORMAL_ERR_INT_STATUS_REG2,
					       value);
			break;
		}
	}

	pci_read_config_dword(pdev, PCIE_GLI_9767_SDHC_CAP, &value);
	if (value & PCIE_GLI_9767_SDHC_CAP_SDEI_RESULT) {
		pci_read_config_dword(pdev, PCIE_GLI_9767_SD_EXPRESS_CTL, &value);
		value |= PCIE_GLI_9767_SD_EXPRESS_CTL_SD_EXPRESS_MODE;
		pci_write_config_dword(pdev, PCIE_GLI_9767_SD_EXPRESS_CTL, value);
	} else {
		mmc->ios.timing &= ~(MMC_TIMING_SD_EXP | MMC_TIMING_SD_EXP_1_2V);

		value = sdhci_readb(host, SDHCI_POWER_CONTROL);
		value &= ~(SDHCI_VDD2_POWER_180 | SDHCI_VDD2_POWER_ON);
		sdhci_writeb(host, value, SDHCI_POWER_CONTROL);

		value = sdhci_readw(host, SDHCI_CLOCK_CONTROL);
		value |= (SDHCI_CLOCK_CARD_EN | SDHCI_CLOCK_PLL_EN);
		sdhci_writew(host, value, SDHCI_CLOCK_CONTROL);
	}

	pci_read_config_dword(pdev, PCIE_GLI_9767_CFG, &value);
	value &= ~PCIE_GLI_9767_CFG_LOW_PWR_OFF;
	pci_write_config_dword(pdev, PCIE_GLI_9767_CFG, value);
	gl9767_vhs_read(pdev);

	return 0;
}

static void gl9767_vendor_init(struct sdhci_host *host)
{
	struct sdhci_pci_slot *slot = sdhci_priv(host);
	struct pci_dev *pdev = slot->chip->pdev;
	u32 value;

	gl9767_vhs_write(pdev);

	pci_read_config_dword(pdev, PCIE_GLI_9767_UHS2_PHY_SET_REG1, &value);
	value |= FIELD_PREP(PCIE_GLI_9767_UHS2_PHY_SET_REG1_SERDES_INTR,
			    PCIE_GLI_9767_UHS2_PHY_SET_REG1_SERDES_INTR_VALUE);
	pci_write_config_dword(pdev, PCIE_GLI_9767_UHS2_PHY_SET_REG1, value);

	pci_read_config_dword(pdev, PCIE_GLI_9767_UHS2_PHY_SET_REG2, &value);
	value |= FIELD_PREP(PCIE_GLI_9767_UHS2_PHY_SET_REG2_SSC_PPM_SETTING,
			    PCIE_GLI_9767_UHS2_PHY_SET_REG2_SSC_PPM_SETTING_VALUE);
	pci_write_config_dword(pdev, PCIE_GLI_9767_UHS2_PHY_SET_REG2, value);

	pci_read_config_dword(pdev, PCIE_GLI_9767_UHS2_CTL1, &value);
	value |= FIELD_PREP(PCIE_GLI_9767_UHS2_CTL1_TRANS_PASS,
			    PCIE_GLI_9767_UHS2_CTL1_TRANS_PASS_VALUE) |
		 FIELD_PREP(PCIE_GLI_9767_UHS2_CTL1_DECODING_CTL,
			    PCIE_GLI_9767_UHS2_CTL1_DECODING_CTL_VALUE) |
		 FIELD_PREP(PCIE_GLI_9767_UHS2_CTL1_SERDES_TRAN,
			    PCIE_GLI_9767_UHS2_CTL1_SERDES_TRAN_VALUE) |
		 FIELD_PREP(PCIE_GLI_9767_UHS2_CTL1_SERDES_RECV,
			    PCIE_GLI_9767_UHS2_CTL1_SERDES_RECV_VALUE) |
		 FIELD_PREP(PCIE_GLI_9767_UHS2_CTL1_DIR_TRANS,
			    PCIE_GLI_9767_UHS2_CTL1_DIR_TRANS_VALUE) |
		 FIELD_PREP(PCIE_GLI_9767_UHS2_CTL1_DIR_RECV,
			    PCIE_GLI_9767_UHS2_CTL1_DIR_RECV_VALUE) |
		 FIELD_PREP(PCIE_GLI_9767_UHS2_CTL1_PDRST,
			    PCIE_GLI_9767_UHS2_CTL1_PDRST_VALUE);
	pci_write_config_dword(pdev, PCIE_GLI_9767_UHS2_CTL1, value);

	pci_read_config_dword(pdev, PCIE_GLI_9767_UHS2_CTL2, &value);
	value |= FIELD_PREP(PCIE_GLI_9767_UHS2_CTL2_ZC,
			    PCIE_GLI_9767_UHS2_CTL2_ZC_VALUE) |
		 FIELD_PREP(PCIE_GLI_9767_UHS2_CTL2_ZC_CTL,
			    PCIE_GLI_9767_UHS2_CTL2_ZC_CTL_VALUE);
	pci_write_config_dword(pdev, PCIE_GLI_9767_UHS2_CTL2, value);

	gl9767_vhs_read(pdev);
}

static void sdhci_gl9767_set_power(struct sdhci_host *host, unsigned char mode,	unsigned short vdd)
{
	struct sdhci_pci_slot *slot = sdhci_priv(host);
	struct pci_dev *pdev = slot->chip->pdev;
	u32 value;

	if (mmc_card_uhs2(host->mmc)) {
		gl9767_vhs_write(pdev);

		pci_read_config_dword(pdev, PCIE_GLI_9767_SD_DATA_MULTI_CTL, &value);
		value |= PCIE_GLI_9767_SD_DATA_MULTI_CTL_SELECT_UHS2 |
			 PCIE_GLI_9767_SD_DATA_MULTI_CTL_UHS2_SWITCH_CTL;
		pci_write_config_dword(pdev, PCIE_GLI_9767_SD_DATA_MULTI_CTL, value);

		gl9767_vhs_read(pdev);

		sdhci_gli_overcurrent_event_enable(host, false);
		__gl9767_uhs2_set_power(host, mode, vdd);
		sdhci_gli_overcurrent_event_enable(host, true);
	} else {
		gl9767_vhs_write(pdev);

		pci_read_config_dword(pdev, PCIE_GLI_9767_SD_DATA_MULTI_CTL, &value);
		value &= ~(PCIE_GLI_9767_SD_DATA_MULTI_CTL_SELECT_UHS2 |
			   PCIE_GLI_9767_SD_DATA_MULTI_CTL_UHS2_SWITCH_CTL);
		pci_write_config_dword(pdev, PCIE_GLI_9767_SD_DATA_MULTI_CTL, value);

		gl9767_vhs_read(pdev);

		sdhci_gli_overcurrent_event_enable(host, false);
		sdhci_set_power(host, mode, vdd);
		sdhci_gli_overcurrent_event_enable(host, true);
	}
}

static int gli_probe_slot_gl9750(struct sdhci_pci_slot *slot)
{
	struct sdhci_host *host = slot->host;

	gl9750_hw_setting(host);
	gli_pcie_enable_msi(slot);
	slot->host->mmc->caps2 |= MMC_CAP2_NO_SDIO;
	sdhci_enable_v4_mode(host);

	return 0;
}

static int gli_probe_slot_gl9755(struct sdhci_pci_slot *slot)
{
	struct pci_dev *pdev = slot->chip->pdev;
	struct sdhci_host *host = slot->host;

	gl9755_parse_dt(slot);
	gl9755_hw_setting(slot);
	gli_pcie_enable_msi(slot);
	slot->host->mmc->caps2 |= MMC_CAP2_NO_SDIO;
	host->mmc_host_ops.execute_tuning = gl9755_execute_tuning;
	sdhci_enable_v4_mode(host);
	gl9755_save_delay_defaults(host);
	gl9755_vendor_init(host);

	/*
	 * Entering D3hot on an empty slot requires either PCIe PME wake
	 * capability or an external CD GPIO so card insertion still wakes it.
	 * Disallow direct_complete across system sleep so a port power cut
	 * during S2R always runs gl9755_resume() to restore vendor registers
	 * and MSI state instead of leaving the chip uninitialized.
	 */
	if (!pci_dev_run_wake(pdev) &&
	    !device_property_present(&pdev->dev, "cd-gpios"))
		slot->chip->allow_runtime_pm = false;
	else if (slot->chip->allow_runtime_pm)
		dev_pm_set_driver_flags(&pdev->dev, DPM_FLAG_NO_DIRECT_COMPLETE);

	return 0;
}

static void gli_remove_slot_gl9755(struct sdhci_pci_slot *slot, int dead)
{
	gl9755_rpm_bus_off(slot->host);
}

static int gli_probe_slot_gl9767(struct sdhci_pci_slot *slot)
{
	struct sdhci_host *host = slot->host;

	gli_set_9767(host);
	gl9767_hw_setting(slot);
	gli_pcie_enable_msi(slot);
	slot->host->mmc->caps2 |= MMC_CAP2_NO_SDIO;
	host->mmc->caps2 |= MMC_CAP2_SD_EXP;
	host->mmc_host_ops.init_sd_express = gl9767_init_sd_express;
	sdhci_enable_v4_mode(host);
	gl9767_vendor_init(host);

	return 0;
}

static void sdhci_gli_voltage_switch(struct sdhci_host *host)
{
	/*
	 * According to Section 3.6.1 signal voltage switch procedure in
	 * SD Host Controller Simplified Spec. 4.20, steps 6~8 are as
	 * follows:
	 * (6) Set 1.8V Signal Enable in the Host Control 2 register.
	 * (7) Wait 5ms. 1.8V voltage regulator shall be stable within this
	 *     period.
	 * (8) If 1.8V Signal Enable is cleared by Host Controller, go to
	 *     step (12).
	 *
	 * Wait 5ms after set 1.8V signal enable in Host Control 2 register
	 * to ensure 1.8V signal enable bit is set by GL9750/GL9755.
	 *
	 * ...however, the controller in the NUC10i3FNK4 (a 9755) requires
	 * slightly longer than 5ms before the control register reports that
	 * 1.8V is ready, and far longer still before the card will actually
	 * work reliably.
	 */
	usleep_range(100000, 110000);
}

static void sdhci_gl9755_voltage_switch(struct sdhci_host *host)
{
	struct sdhci_pci_slot *slot = sdhci_priv(host);
	struct pci_dev *pdev = slot->chip->pdev;
	const struct gl9755_tuning *t = &gl9755_priv(host)->tuning;
	u32 val;

	sdhci_gli_voltage_switch(host);

	if (t->tx1_invert != GL9755_DT_UNSET) {
		gl9755_wt_on(pdev);
		pci_read_config_dword(pdev, PCI_GLI_9755_MISC, &val);
		if (val != U32_MAX) {
			val &= ~PCI_GLI_9755_MISC_TX1_INV;
			val |= FIELD_PREP(PCI_GLI_9755_MISC_TX1_INV,
					  t->tx1_invert);
			pci_write_config_dword(pdev, PCI_GLI_9755_MISC, val);
		}
		gl9755_wt_off(pdev);
	}
}

static void sdhci_gl9767_voltage_switch(struct sdhci_host *host)
{
	/*
	 * According to Section 3.6.1 signal voltage switch procedure in
	 * SD Host Controller Simplified Spec. 4.20, steps 6~8 are as
	 * follows:
	 * (6) Set 1.8V Signal Enable in the Host Control 2 register.
	 * (7) Wait 5ms. 1.8V voltage regulator shall be stable within this
	 *     period.
	 * (8) If 1.8V Signal Enable is cleared by Host Controller, go to
	 *     step (12).
	 *
	 * Wait 5ms after set 1.8V signal enable in Host Control 2 register
	 * to ensure 1.8V signal enable bit is set by GL9767.
	 *
	 */
	usleep_range(5000, 5500);
}

static void sdhci_gl9750_reset(struct sdhci_host *host, u8 mask)
{
	sdhci_reset(host, mask);
	gli_set_9750(host);
}

static u32 sdhci_gl9750_readl(struct sdhci_host *host, int reg)
{
	u32 value;

	value = readl(host->ioaddr + reg);
	if (unlikely(reg == SDHCI_MAX_CURRENT && !(value & 0xff)))
		value |= 0xc8;

	return value;
}

static void gl9763e_hs400_enhanced_strobe(struct mmc_host *mmc,
					  struct mmc_ios *ios)
{
	struct sdhci_host *host = mmc_priv(mmc);
	u32 val;

	val = sdhci_readl(host, SDHCI_GLI_9763E_HS400_ES_REG);
	if (ios->enhanced_strobe)
		val |= SDHCI_GLI_9763E_HS400_ES_BIT;
	else
		val &= ~SDHCI_GLI_9763E_HS400_ES_BIT;

	sdhci_writel(host, val, SDHCI_GLI_9763E_HS400_ES_REG);
}

static void gl9763e_set_low_power_negotiation(struct sdhci_pci_slot *slot,
					      bool enable)
{
	struct pci_dev *pdev = slot->chip->pdev;
	u32 value;

	pci_read_config_dword(pdev, PCIE_GLI_9763E_VHS, &value);
	value &= ~GLI_9763E_VHS_REV;
	value |= FIELD_PREP(GLI_9763E_VHS_REV, GLI_9763E_VHS_REV_W);
	pci_write_config_dword(pdev, PCIE_GLI_9763E_VHS, value);

	pci_read_config_dword(pdev, PCIE_GLI_9763E_CFG, &value);

	if (enable)
		value &= ~GLI_9763E_CFG_LPSN_DIS;
	else
		value |= GLI_9763E_CFG_LPSN_DIS;

	pci_write_config_dword(pdev, PCIE_GLI_9763E_CFG, value);

	pci_read_config_dword(pdev, PCIE_GLI_9763E_VHS, &value);
	value &= ~GLI_9763E_VHS_REV;
	value |= FIELD_PREP(GLI_9763E_VHS_REV, GLI_9763E_VHS_REV_R);
	pci_write_config_dword(pdev, PCIE_GLI_9763E_VHS, value);
}

static void sdhci_set_gl9763e_signaling(struct sdhci_host *host,
					unsigned int timing)
{
	u16 ctrl_2;

	ctrl_2 = sdhci_readw(host, SDHCI_HOST_CONTROL2);
	ctrl_2 &= ~SDHCI_CTRL_UHS_MASK;
	if (timing == MMC_TIMING_MMC_HS200)
		ctrl_2 |= SDHCI_CTRL_UHS_SDR104;
	else if (timing == MMC_TIMING_MMC_HS)
		ctrl_2 |= SDHCI_CTRL_UHS_SDR25;
	else if (timing == MMC_TIMING_MMC_DDR52)
		ctrl_2 |= SDHCI_CTRL_UHS_DDR50;
	else if (timing == MMC_TIMING_MMC_HS400)
		ctrl_2 |= SDHCI_GLI_9763E_CTRL_HS400;

	sdhci_writew(host, ctrl_2, SDHCI_HOST_CONTROL2);
}

static void sdhci_gl9763e_dumpregs(struct mmc_host *mmc)
{
	sdhci_dumpregs(mmc_priv(mmc));
}

static void sdhci_gl9763e_cqe_pre_enable(struct mmc_host *mmc)
{
	struct cqhci_host *cq_host = mmc->cqe_private;
	u32 value;

	value = cqhci_readl(cq_host, CQHCI_CFG);
	value |= CQHCI_ENABLE;
	cqhci_writel(cq_host, value, CQHCI_CFG);
}

static void sdhci_gl9763e_cqe_enable(struct mmc_host *mmc)
{
	struct sdhci_host *host = mmc_priv(mmc);

	sdhci_writew(host, GLI_9763E_CQE_TRNS_MODE, SDHCI_TRANSFER_MODE);
	sdhci_cqe_enable(mmc);
}

static u32 sdhci_gl9763e_cqhci_irq(struct sdhci_host *host, u32 intmask)
{
	int cmd_error = 0;
	int data_error = 0;

	if (!sdhci_cqe_irq(host, intmask, &cmd_error, &data_error))
		return intmask;

	cqhci_irq(host->mmc, cmd_error, data_error);

	return 0;
}

static void sdhci_gl9763e_cqe_post_disable(struct mmc_host *mmc)
{
	struct sdhci_host *host = mmc_priv(mmc);
	struct cqhci_host *cq_host = mmc->cqe_private;
	u32 value;

	value = cqhci_readl(cq_host, CQHCI_CFG);
	value &= ~CQHCI_ENABLE;
	cqhci_writel(cq_host, value, CQHCI_CFG);
	sdhci_writew(host, 0x0, SDHCI_TRANSFER_MODE);
}

static const struct cqhci_host_ops sdhci_gl9763e_cqhci_ops = {
	.enable         = sdhci_gl9763e_cqe_enable,
	.disable        = sdhci_cqe_disable,
	.dumpregs       = sdhci_gl9763e_dumpregs,
	.pre_enable     = sdhci_gl9763e_cqe_pre_enable,
	.post_disable   = sdhci_gl9763e_cqe_post_disable,
};

static int gl9763e_add_host(struct sdhci_pci_slot *slot)
{
	struct device *dev = &slot->chip->pdev->dev;
	struct sdhci_host *host = slot->host;
	struct cqhci_host *cq_host;
	bool dma64;
	int ret;

	ret = sdhci_setup_host(host);
	if (ret)
		return ret;

	cq_host = devm_kzalloc_obj(dev, *cq_host);
	if (!cq_host) {
		ret = -ENOMEM;
		goto cleanup;
	}

	cq_host->mmio = host->ioaddr + SDHCI_GLI_9763E_CQE_BASE_ADDR;
	cq_host->ops = &sdhci_gl9763e_cqhci_ops;

	dma64 = host->flags & SDHCI_USE_64_BIT_DMA;
	if (dma64)
		cq_host->caps |= CQHCI_TASK_DESC_SZ_128;

	ret = cqhci_init(cq_host, host->mmc, dma64);
	if (ret)
		goto cleanup;

	ret = __sdhci_add_host(host);
	if (ret)
		goto cleanup;

	/* Disable LPM negotiation to avoid entering L1 state. */
	gl9763e_set_low_power_negotiation(slot, false);

	return 0;

cleanup:
	sdhci_cleanup_host(host);
	return ret;
}

static void gl9763e_hw_setting(struct sdhci_pci_slot *slot)
{
	struct pci_dev *pdev = slot->chip->pdev;
	u32 value;

	pci_read_config_dword(pdev, PCIE_GLI_9763E_VHS, &value);
	value &= ~GLI_9763E_VHS_REV;
	value |= FIELD_PREP(GLI_9763E_VHS_REV, GLI_9763E_VHS_REV_W);
	pci_write_config_dword(pdev, PCIE_GLI_9763E_VHS, value);

	pci_read_config_dword(pdev, PCIE_GLI_9763E_SCR, &value);
	value |= GLI_9763E_SCR_AXI_REQ;
	pci_write_config_dword(pdev, PCIE_GLI_9763E_SCR, value);

	pci_read_config_dword(pdev, PCIE_GLI_9763E_MMC_CTRL, &value);
	value &= ~GLI_9763E_HS400_SLOW;
	pci_write_config_dword(pdev, PCIE_GLI_9763E_MMC_CTRL, value);

	pci_read_config_dword(pdev, PCIE_GLI_9763E_CFG2, &value);
	value &= ~GLI_9763E_CFG2_L1DLY;
	/* set ASPM L1 entry delay to 21us */
	value |= FIELD_PREP(GLI_9763E_CFG2_L1DLY, GLI_9763E_CFG2_L1DLY_MID);
	pci_write_config_dword(pdev, PCIE_GLI_9763E_CFG2, value);

	pci_read_config_dword(pdev, PCIE_GLI_9763E_CLKRXDLY, &value);
	value &= ~GLI_9763E_HS400_RXDLY;
	value |= FIELD_PREP(GLI_9763E_HS400_RXDLY, GLI_9763E_HS400_RXDLY_5);
	pci_write_config_dword(pdev, PCIE_GLI_9763E_CLKRXDLY, value);

	/* mask the replay timer timeout of AER */
	sdhci_gli_mask_replay_timer_timeout(pdev);

	pci_read_config_dword(pdev, PCIE_GLI_9763E_VHS, &value);
	value &= ~GLI_9763E_VHS_REV;
	value |= FIELD_PREP(GLI_9763E_VHS_REV, GLI_9763E_VHS_REV_R);
	pci_write_config_dword(pdev, PCIE_GLI_9763E_VHS, value);
}

#ifdef CONFIG_PM
static int gl9755_runtime_suspend(struct sdhci_pci_chip *chip)
{
	struct sdhci_pci_slot *slot = chip->slots[0];
	struct sdhci_host *host = slot->host;
	struct gl9755_host *gl9755 = gl9755_priv(host);
	unsigned long flags;
	bool present;
	u8 wake;

	gl9755->rpm_card_present =
		!!(sdhci_readl(host, SDHCI_PRESENT_STATE) & SDHCI_CARD_PRESENT);

	sdhci_runtime_suspend_host(host);

	if (chip->rpm_retune && host->tuning_mode != SDHCI_TUNING_MODE_3)
		mmc_retune_needed(host->mmc);

	/*
	 * Arm SDHCI card-insert/remove wakeup bits (leaving signal interrupts
	 * masked) so GL9755 asserts PCIe PME from D3hot when media is inserted
	 * without an external CD GPIO.
	 */
	if (slot->cd_idx < 0 &&
	    !(host->mmc->caps & (MMC_CAP_NONREMOVABLE | MMC_CAP_NEEDS_POLL))) {
		spin_lock_irqsave(&host->lock, flags);
		sdhci_writel(host, SDHCI_INT_CARD_INSERT | SDHCI_INT_CARD_REMOVE,
			     SDHCI_INT_STATUS);
		wake = sdhci_readb(host, SDHCI_WAKE_UP_CONTROL);
		wake |= SDHCI_WAKE_ON_INSERT | SDHCI_WAKE_ON_REMOVE;
		sdhci_writeb(host, wake, SDHCI_WAKE_UP_CONTROL);
		sdhci_writel(host, host->ier | SDHCI_INT_CARD_INSERT |
			     SDHCI_INT_CARD_REMOVE, SDHCI_INT_ENABLE);
		present = !!(sdhci_readl(host, SDHCI_PRESENT_STATE) &
			     SDHCI_CARD_PRESENT);
		spin_unlock_irqrestore(&host->lock, flags);

		if (present != gl9755->rpm_card_present) {
			wake &= ~(SDHCI_WAKE_ON_INSERT | SDHCI_WAKE_ON_REMOVE);
			sdhci_writeb(host, wake, SDHCI_WAKE_UP_CONTROL);
			sdhci_runtime_resume_host(host, 0);
			mmc_detect_change(host->mmc, msecs_to_jiffies(200));
			return -EBUSY;
		}
	}

	return 0;
}

static int gl9755_runtime_resume(struct sdhci_pci_chip *chip)
{
	struct sdhci_pci_slot *slot = chip->slots[0];
	struct sdhci_host *host = slot->host;
	struct gl9755_host *gl9755 = gl9755_priv(host);
	u32 intstatus;
	bool present;
	u8 wake;

	intstatus = sdhci_readl(host, SDHCI_INT_STATUS);
	wake = sdhci_readb(host, SDHCI_WAKE_UP_CONTROL);
	if (wake & (SDHCI_WAKE_ON_INSERT | SDHCI_WAKE_ON_REMOVE)) {
		wake &= ~(SDHCI_WAKE_ON_INSERT | SDHCI_WAKE_ON_REMOVE);
		sdhci_writeb(host, wake, SDHCI_WAKE_UP_CONTROL);
	}

	sdhci_runtime_resume_host(host, 0);

	present = !!(sdhci_readl(host, SDHCI_PRESENT_STATE) & SDHCI_CARD_PRESENT);
	if ((intstatus != U32_MAX &&
	     (intstatus & (SDHCI_INT_CARD_INSERT | SDHCI_INT_CARD_REMOVE))) ||
	    present != gl9755->rpm_card_present)
		mmc_detect_change(host->mmc, msecs_to_jiffies(200));

	return 0;
}

static int gl9763e_runtime_suspend(struct sdhci_pci_chip *chip)
{
	struct sdhci_pci_slot *slot = chip->slots[0];
	struct sdhci_host *host = slot->host;
	u16 clock;

	/* Enable LPM negotiation to allow entering L1 state */
	gl9763e_set_low_power_negotiation(slot, true);

	clock = sdhci_readw(host, SDHCI_CLOCK_CONTROL);
	clock &= ~(SDHCI_CLOCK_PLL_EN | SDHCI_CLOCK_CARD_EN);
	sdhci_writew(host, clock, SDHCI_CLOCK_CONTROL);

	return 0;
}

static int gl9763e_runtime_resume(struct sdhci_pci_chip *chip)
{
	struct sdhci_pci_slot *slot = chip->slots[0];
	struct sdhci_host *host = slot->host;
	u16 clock;

	if (host->mmc->ios.power_mode != MMC_POWER_ON)
		return 0;

	clock = sdhci_readw(host, SDHCI_CLOCK_CONTROL);

	clock |= SDHCI_CLOCK_PLL_EN;
	clock &= ~SDHCI_CLOCK_INT_STABLE;
	sdhci_writew(host, clock, SDHCI_CLOCK_CONTROL);

	/* Wait max 150 ms */
	if (read_poll_timeout(sdhci_readw, clock, (clock & SDHCI_CLOCK_INT_STABLE),
			      1000, 150000, false, host, SDHCI_CLOCK_CONTROL)) {
		pr_err("%s: PLL clock never stabilised.\n",
		       mmc_hostname(host->mmc));
		sdhci_dumpregs(host);
	}

	clock |= SDHCI_CLOCK_CARD_EN;
	sdhci_writew(host, clock, SDHCI_CLOCK_CONTROL);

	/* Disable LPM negotiation to avoid entering L1 state. */
	gl9763e_set_low_power_negotiation(slot, false);

	return 0;
}
#endif

#ifdef CONFIG_PM_SLEEP
static int sdhci_pci_gli_resume(struct sdhci_pci_chip *chip)
{
	struct sdhci_pci_slot *slot = chip->slots[0];
	struct sdhci_host *host = slot->host;

	/* Suspend leaves the handler installed when the IRQ is armed for wake. */
	if (!host->irq_wake_enabled) {
		pci_free_irq_vectors(chip->pdev);
		/* Start with the restored INTx IRQ as at probe, in case MSI fails. */
		host->irq = chip->pdev->irq;
		gli_pcie_enable_msi(slot);
		if (host->irq <= 0) {
			host->irq = IRQ_NOTCONNECTED;
			return -ENXIO;
		}
	}

	return sdhci_pci_resume_host(chip);
}

static int gl9755_resume(struct sdhci_pci_chip *chip)
{
	struct sdhci_pci_slot *slot = chip->slots[0];
	struct sdhci_host *host = slot->host;
	u32 val;
	int ret;

	/*
	 * A sleep that takes the reader's power resets its vendor configuration,
	 * which the PCI core's state restore does not cover: set it up again as
	 * at probe before the host resumes.
	 */
	gl9755_hw_setting(slot);
	gl9755_vendor_init(host);

	ret = sdhci_pci_gli_resume(chip);
	if (ret)
		return ret;

	/*
	 * After such a power cut the chip reports an empty slot, with the
	 * card state stable, for most of a second. The detect the core runs
	 * right after resume would take the card that sat in the slot for
	 * removed. Wait for that card to show up again.
	 */
	if (host->mmc->card)
		read_poll_timeout(sdhci_readl, val, val & SDHCI_CARD_PRESENT,
				  10000, 1500000, false, host,
				  SDHCI_PRESENT_STATE);

	return 0;
}

static int gl9763e_resume(struct sdhci_pci_chip *chip)
{
	struct sdhci_pci_slot *slot = chip->slots[0];
	int ret;

	ret = sdhci_pci_gli_resume(chip);
	if (ret)
		return ret;

	ret = cqhci_resume(slot->host->mmc);
	if (ret)
		return ret;

	/*
	 * Disable LPM negotiation to bring device back in sync
	 * with its runtime_pm state.
	 */
	gl9763e_set_low_power_negotiation(slot, false);

	return 0;
}

static int gl9763e_suspend(struct sdhci_pci_chip *chip)
{
	struct sdhci_pci_slot *slot = chip->slots[0];
	int ret;

	/*
	 * Certain SoCs can suspend only with the bus in low-
	 * power state, notably x86 SoCs when using S0ix.
	 * Re-enable LPM negotiation to allow entering L1 state
	 * and entering system suspend.
	 */
	gl9763e_set_low_power_negotiation(slot, true);

	ret = cqhci_suspend(slot->host->mmc);
	if (ret)
		goto err_suspend;

	ret = sdhci_suspend_host(slot->host);
	if (ret)
		goto err_suspend_host;

	return 0;

err_suspend_host:
	cqhci_resume(slot->host->mmc);
err_suspend:
	gl9763e_set_low_power_negotiation(slot, false);
	return ret;
}
#endif

static int gli_probe_slot_gl9763e(struct sdhci_pci_slot *slot)
{
	struct pci_dev *pdev = slot->chip->pdev;
	struct sdhci_host *host = slot->host;
	u32 value;

	host->mmc->caps |= MMC_CAP_8_BIT_DATA |
			   MMC_CAP_1_8V_DDR |
			   MMC_CAP_NONREMOVABLE;
	host->mmc->caps2 |= MMC_CAP2_HS200_1_8V_SDR |
			    MMC_CAP2_HS400_1_8V |
			    MMC_CAP2_HS400_ES |
			    MMC_CAP2_NO_SDIO |
			    MMC_CAP2_NO_SD;

	pci_read_config_dword(pdev, PCIE_GLI_9763E_MB, &value);
	if (!(value & GLI_9763E_MB_CMDQ_OFF))
		if (value & GLI_9763E_MB_ERP_ON)
			host->mmc->caps2 |= MMC_CAP2_CQE | MMC_CAP2_CQE_DCMD;

	gli_pcie_enable_msi(slot);
	host->mmc_host_ops.hs400_enhanced_strobe =
					gl9763e_hs400_enhanced_strobe;
	gl9763e_hw_setting(slot);
	sdhci_enable_v4_mode(host);

	return 0;
}

#define REG_OFFSET_IN_BITS(reg) ((reg) << 3 & 0x18)

static u16 sdhci_gli_readw(struct sdhci_host *host, int reg)
{
	u32 val = readl(host->ioaddr + (reg & ~3));
	u16 word;

	word = (val >> REG_OFFSET_IN_BITS(reg)) & 0xffff;
	return word;
}

static u8 sdhci_gli_readb(struct sdhci_host *host, int reg)
{
	u32 val = readl(host->ioaddr + (reg & ~3));
	u8 byte = (val >> REG_OFFSET_IN_BITS(reg)) & 0xff;

	return byte;
}

static const struct sdhci_ops sdhci_gl9755_ops = {
	.read_w			= sdhci_gli_readw,
	.read_b			= sdhci_gli_readb,
	.set_clock		= sdhci_gl9755_set_clock,
	.set_power		= gl9755_set_power,
	.request_done		= gl9755_request_done,
	.enable_dma		= sdhci_pci_enable_dma,
	.set_bus_width		= sdhci_set_bus_width,
	.reset			= sdhci_gl9755_reset,
	.set_uhs_signaling	= sdhci_gl9755_set_uhs_signaling,
	.voltage_switch		= sdhci_gl9755_voltage_switch,
	.dump_uhs2_regs		= sdhci_uhs2_dump_regs,
	.set_timeout		= sdhci_uhs2_set_timeout,
	.irq			= sdhci_uhs2_irq,
	.uhs2_pre_detect_init	= gl9755_uhs2_pre_detect_init,
};

const struct sdhci_pci_fixes sdhci_gl9755 = {
	.quirks		= SDHCI_QUIRK_NO_ENDATTR_IN_NOPDESC,
	.quirks2	= SDHCI_QUIRK2_BROKEN_DDR50,
	.probe_slot	= gli_probe_slot_gl9755,
	.remove_slot	= gli_remove_slot_gl9755,
	.add_host	= sdhci_pci_uhs2_add_host,
	.remove_host	= sdhci_pci_uhs2_remove_host,
	.ops            = &sdhci_gl9755_ops,
	.priv_size	= sizeof(struct gl9755_host),
#ifdef CONFIG_PM_SLEEP
	.resume         = gl9755_resume,
#endif
#ifdef CONFIG_PM
	.runtime_suspend = gl9755_runtime_suspend,
	.runtime_resume  = gl9755_runtime_resume,
	.allow_runtime_pm = true,
#endif
};

static const struct sdhci_ops sdhci_gl9750_ops = {
	.read_w			= sdhci_gli_readw,
	.read_b			= sdhci_gli_readb,
	.read_l                 = sdhci_gl9750_readl,
	.set_clock		= sdhci_gl9750_set_clock,
	.enable_dma		= sdhci_pci_enable_dma,
	.set_bus_width		= sdhci_set_bus_width,
	.reset			= sdhci_gl9750_reset,
	.set_uhs_signaling	= sdhci_set_uhs_signaling,
	.voltage_switch		= sdhci_gli_voltage_switch,
	.platform_execute_tuning = gl9750_execute_tuning,
};

const struct sdhci_pci_fixes sdhci_gl9750 = {
	.quirks		= SDHCI_QUIRK_NO_ENDATTR_IN_NOPDESC,
	.quirks2	= SDHCI_QUIRK2_BROKEN_DDR50,
	.probe_slot	= gli_probe_slot_gl9750,
	.ops            = &sdhci_gl9750_ops,
#ifdef CONFIG_PM_SLEEP
	.resume         = sdhci_pci_gli_resume,
#endif
};

static const struct sdhci_ops sdhci_gl9763e_ops = {
	.set_clock		= sdhci_set_clock,
	.enable_dma		= sdhci_pci_enable_dma,
	.set_bus_width		= sdhci_set_bus_width,
	.reset			= sdhci_and_cqhci_reset,
	.set_uhs_signaling	= sdhci_set_gl9763e_signaling,
	.voltage_switch		= sdhci_gli_voltage_switch,
	.irq                    = sdhci_gl9763e_cqhci_irq,
};

const struct sdhci_pci_fixes sdhci_gl9763e = {
	.quirks		= SDHCI_QUIRK_NO_ENDATTR_IN_NOPDESC,
	.probe_slot	= gli_probe_slot_gl9763e,
	.ops            = &sdhci_gl9763e_ops,
#ifdef CONFIG_PM_SLEEP
	.resume		= gl9763e_resume,
	.suspend	= gl9763e_suspend,
#endif
#ifdef CONFIG_PM
	.runtime_suspend = gl9763e_runtime_suspend,
	.runtime_resume  = gl9763e_runtime_resume,
	.allow_runtime_pm = true,
#endif
	.add_host       = gl9763e_add_host,
};

static const struct sdhci_ops sdhci_gl9767_ops = {
	.set_clock		 = sdhci_gl9767_set_clock,
	.enable_dma		 = sdhci_pci_enable_dma,
	.set_bus_width		 = sdhci_set_bus_width,
	.reset			 = sdhci_gl9767_reset,
	.set_uhs_signaling	 = sdhci_set_uhs_signaling,
	.voltage_switch		 = sdhci_gl9767_voltage_switch,
	.dump_uhs2_regs		 = sdhci_uhs2_dump_regs,
	.set_timeout		 = sdhci_uhs2_set_timeout,
	.irq			 = sdhci_uhs2_irq,
	.set_power		 = sdhci_gl9767_set_power,
	.uhs2_pre_detect_init	 = sdhci_gli_pre_detect_init,
	.card_event		 = sdhci_gl9767_card_event,
};

const struct sdhci_pci_fixes sdhci_gl9767 = {
	.quirks		= SDHCI_QUIRK_NO_ENDATTR_IN_NOPDESC,
	.quirks2	= SDHCI_QUIRK2_BROKEN_DDR50,
	.probe_slot	= gli_probe_slot_gl9767,
	.add_host	= sdhci_pci_uhs2_add_host,
	.remove_host	= sdhci_pci_uhs2_remove_host,
	.ops		= &sdhci_gl9767_ops,
#ifdef CONFIG_PM_SLEEP
	.resume		= sdhci_pci_gli_resume,
#endif
};
