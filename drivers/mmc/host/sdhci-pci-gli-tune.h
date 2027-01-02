/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SDHCI_PCI_GLI_TUNE_H
#define SDHCI_PCI_GLI_TUNE_H

#include <linux/mmc/host.h>
#include <linux/types.h>

/*
 * What the GL9755 does after an SDR104 tuning run (gl9755_execute_tuning()).
 * sdhci falls back to a fixed sampling clock when tuning finds no sampling
 * point; at SDR104 such a card fails every transfer, so that is not an end:
 *
 * - failed at 205 MHz with SSC: tune again at 200 MHz without SSC;
 * - failed at 200 MHz without SSC: leave SDR104 for this card, so the core
 *   initialises it again in the next mode down (SDR50 at 100 MHz).
 */
enum gl9755_tune_step {
	GL9755_TUNE_DONE,
	GL9755_TUNE_RETRY_200MHZ,
	GL9755_TUNE_DROP_SDR104,
};

static inline enum gl9755_tune_step gl9755_tune_next(unsigned char timing,
						     bool tuning_failed,
						     bool at_ssc_clock)
{
	if (!tuning_failed || timing != MMC_TIMING_UHS_SDR104)
		return GL9755_TUNE_DONE;
	return at_ssc_clock ? GL9755_TUNE_RETRY_200MHZ : GL9755_TUNE_DROP_SDR104;
}

/*
 * Whether a power-off forgets what was learned about the card's clock: only
 * once the card has left the slot. A failed attach powers the slot off with
 * no card attached too, and the core then tries the same card again; it has
 * to come back in the lower mode, not at the clock that just failed.
 */
static inline bool gl9755_forget_card(bool card_attached, int card_present)
{
	return !card_attached && card_present == 0;
}

#endif /* SDHCI_PCI_GLI_TUNE_H */
