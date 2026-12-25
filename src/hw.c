/*
 * Hardware interface copyright (c) 2015 South Silicon Valley Microelectronics Inc.
 * Hardware interface copyright (c) 2015 iComm Corporation
 * Fresh rewrite: SSV6K contributors.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <linux/etherdevice.h>
#include <linux/unaligned.h>

#include "ssv6k.h"
#include "ssv_firmware_version.h"

/* The second MAC/BSSID register word contains only address bytes 4 and 5. */
static u32 ssv6k_mac_high_word(const u8 *addr)
{
	/* The hardware register uses only bits 15:0 of the second word. */
	return (u32)addr[4] | ((u32)addr[5] << 8);
}

static int ssv6k_hw_write_mac(struct ssv6k_dev *dev)
{
	int ret;

	ret = ssv6k_sdio_write_reg(dev, ADR_STA_MAC_0,
				   get_unaligned_le32(dev->mac_addr));
	if (ret)
		return ret;
	return ssv6k_sdio_write_reg(dev, ADR_STA_MAC_1,
				    ssv6k_mac_high_word(dev->mac_addr));
}

static int ssv6k_hw_write_bssid(struct ssv6k_dev *dev)
{
	int ret;

	ret = ssv6k_sdio_write_reg(dev, ADR_BSSID_0,
				   get_unaligned_le32(dev->bssid));
	if (ret)
		return ret;
	return ssv6k_sdio_write_reg(dev, ADR_BSSID_1,
				    ssv6k_mac_high_word(dev->bssid));
}

/* Cache the BSSID before firmware is loaded and write it when possible. */
int ssv6k_hw_set_bssid(struct ssv6k_dev *dev, const u8 *bssid)
{
	int ret = 0;

	if (!bssid)
		return -EINVAL;
	mutex_lock(&dev->lock);
	ether_addr_copy(dev->bssid, bssid);
	if (dev->firmware_loaded)
		ret = ssv6k_hw_write_bssid(dev);
	mutex_unlock(&dev->lock);
	return ret;
}

static int ssv6k_hw_enable_phy_master(struct ssv6k_dev *dev)
{
	u32 reg;
	int ret;

	ret = ssv6k_sdio_read_reg(dev, ADR_PHY_EN_1, &reg);
	if (ret)
		return ret;
	reg |= BIT(0);
	return ssv6k_sdio_write_reg(dev, ADR_PHY_EN_1, reg);
}

/*
 * Start sequence: program identity, initialize RF, load and verify firmware,
 * enable RX interrupts for IQ calibration, then tune the selected channel.
 * dev->lock serializes this sequence with stop and channel changes.
 */
int ssv6k_hw_start(struct ssv6k_dev *dev)
{
	u32 info_size;
	u32 version;
	u8 channel;
	int ret;
	int reset_ret;

	mutex_lock(&dev->lock);
	if (dev->running || READ_ONCE(dev->starting)) {
		ret = dev->running ? 0 : -EBUSY;
		goto out_unlock;
	}
	dev->starting = true;
	dev->stop_requested = false;

	ret = ssv6k_hw_write_mac(dev);
	if (ret)
		goto out_start_done;
	ret = ssv6k_hw_write_bssid(dev);
	if (ret)
		goto out_start_done;

	ret = ssv6k_sdio_write_reg(dev, ADR_RX_FLOW_DATA,
				   M_ENG_MACRX | (M_ENG_ENCRYPT_SEC << 4) |
				   (M_ENG_HWHCI << 8));
	if (ret)
		goto out_start_done;
	ret = ssv6k_sdio_write_reg(dev, ADR_RX_FLOW_MNG,
				   M_ENG_MACRX | (M_ENG_HWHCI << 4));
	if (ret)
		goto out_start_done;
	ret = ssv6k_sdio_write_reg(dev, ADR_RX_FLOW_CTRL,
				   M_ENG_MACRX | (M_ENG_HWHCI << 4));
	if (ret)
		goto out_start_done;
	ret = ssv6k_sdio_write_reg(dev, ADR_SDIO_MASK, 0xfffe1fff);
	if (ret)
		goto out_start_done;

	/* Descriptor layout: 80-byte TX header and 36-byte RX header plus
	 * a four-byte PHY trailer. Shifts are from the hardware reference.
	 */
	info_size = TXPB_OFFSET |
		    (SSV6K_TX_DESC_LEN << 8) |
		    (SSV6K_RX_HEADER_LEN << 16) |
		    (0x04 << 24);
	ret = ssv6k_sdio_write_reg(dev, ADR_HCI_TX_RX_INFO_SIZE, info_size);
	if (ret)
		goto out_start_done;

	if (!dev->chip_identity_valid) {
		ret = ssv6k_rf_read_chip_identity(dev);
		if (ret)
			dev_warn(dev->dev,
				 "chip identity read failed (%d); using generic RF settings\n",
				 ret);
	}
	ret = ssv6k_rf_init(dev);
	if (ret)
		goto out_start_done;

	if (!dev->firmware_loaded) {
		ret = ssv6k_sdio_load_firmware(dev, SSV6K_FIRMWARE_NAME);
		if (ret)
			goto out_start_done;
	}

	ret = ssv6k_sdio_read_reg(dev, ADR_TX_SEG, &version);
	if (ret)
		goto out_start_done;
	if (version != ssv_firmware_version) {
		dev_err(dev->dev, "unexpected firmware version %#x (expected %#x)\n",
			version, ssv_firmware_version);
		reset_ret = ssv6k_sdio_write_reg(dev, ADR_BRG_SW_RST, 1);
		if (reset_ret) {
			dev_err(dev->dev, "failed to reset bad firmware: %d\n",
				reset_ret);
		} else {
			dev->firmware_loaded = false;
		}
		ret = -EINVAL;
		goto out_start_done;
	}

	/* The reference enables the PHY master bit after firmware validation
	 * and before starting IQ calibration.
	 */
	ret = ssv6k_hw_enable_phy_master(dev);
	if (ret)
		goto out_start_done;

	if (READ_ONCE(dev->stop_requested)) {
		ret = -ECANCELED;
		goto out_start_done;
	}

	/* RX must be active before IQ calibration so its completion event
	 * can be received while mac80211 has not started the device yet.
	 */
	ret = ssv6k_sdio_irq_enable(dev);
	if (ret)
		goto out_start_done;
	ret = ssv6k_rf_iq_calibrate(dev);
	if (ret)
		goto out_irq_disable;

	ret = ssv6k_sdio_write_reg(dev, ADR_PHY_EN_1, 0x217f);
	if (ret)
		goto out_irq_disable;
	channel = dev->channel;
	if (dev->hw->conf.chandef.chan)
		channel = dev->hw->conf.chandef.chan->hw_value;
	if (!channel)
		channel = 1;
	ret = ssv6k_rf_set_channel(dev, channel);
	if (ret)
		goto out_irq_disable;

	if (READ_ONCE(dev->stop_requested)) {
		ret = -ECANCELED;
		goto out_irq_disable;
	}
	dev->running = true;
	dev_info(dev->dev, "SSV6051 hardware started\n");
	goto out_start_done;

out_irq_disable:
	ssv6k_sdio_irq_disable(dev);
out_start_done:
	dev->starting = false;
	wake_up(&dev->start_wait_q);
out_unlock:
	mutex_unlock(&dev->lock);
	return ret;
}

/*
 * Request cancellation and wait for start to finish before disabling RX/RF.
 * The RX workqueue is cancelled after the hardware has been stopped.
 */
void ssv6k_hw_stop(struct ssv6k_dev *dev)
{
	int ret;

	WRITE_ONCE(dev->stop_requested, true);
	WRITE_ONCE(dev->running, false);
	if (READ_ONCE(dev->starting))
		ssv6k_iq_set_state(dev, SSV6K_IQ_CALI_FAILED);
	wait_event(dev->start_wait_q, !READ_ONCE(dev->starting));

	mutex_lock(&dev->lock);
	WRITE_ONCE(dev->running, false);
	ssv6k_sdio_irq_disable(dev);
	ret = ssv6k_rf_restore(dev);
	if (ret)
		dev_err(dev->dev, "failed to restore RF channel overrides: %d\n",
			ret);
	if (dev->firmware_loaded) {
		ret = ssv6k_sdio_write_reg(dev, ADR_BRG_SW_RST, 1);
		if (ret)
			dev_err(dev->dev, "failed to reset SSV hardware: %d\n",
				ret);
		else
			dev->firmware_loaded = false;
	}
	dev->stop_requested = false;
	mutex_unlock(&dev->lock);
	cancel_work_sync(&dev->rx_work);
}
