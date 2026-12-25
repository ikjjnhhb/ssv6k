/*
 * Hardware interface copyright (c) 2015 South Silicon Valley Microelectronics Inc.
 * Hardware interface copyright (c) 2015 iComm Corporation
 * Fresh rewrite: SSV6K contributors.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <linux/etherdevice.h>
#include <linux/unaligned.h>
#include <linux/jiffies.h>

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
	if (READ_ONCE(dev->removing) || READ_ONCE(dev->stop_requested)) {
		mutex_unlock(&dev->lock);
		return -ECANCELED;
	}
	ether_addr_copy(dev->bssid, bssid);
	if (READ_ONCE(dev->firmware_loaded))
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

static u8 ssv6k_hw_selected_channel(struct ssv6k_dev *dev)
{
	u8 channel = READ_ONCE(dev->channel);

	if (dev->hw->conf.chandef.chan)
		channel = dev->hw->conf.chandef.chan->hw_value;
	return channel ? channel : 6;
}

/*
 * Cleanup is called with dev->lock held. TX, IRQ, and RX activity is stopped
 * before RF or firmware reset so no packet worker can issue SDIO I/O during it.
 */
static int ssv6k_hw_cleanup_locked(struct ssv6k_dev *dev)
{
	int ret = 0;
	int rf_ret = 0;
	int err;

	WRITE_ONCE(dev->rx_enabled, false);
	/* No new TX may be queued while RF or firmware is being reset. */
	ssv6k_tx_quiesce(dev);
	err = ssv6k_sdio_irq_disable(dev);
	if (err)
		ret = err;
	cancel_work_sync(&dev->rx_work);

	if (READ_ONCE(dev->rf_initialized) || READ_ONCE(dev->rf_override_active)) {
		err = ssv6k_rf_disable(dev);
		if (err) {
			dev_err(dev->dev, "failed to disable RF: %d\n", err);
			rf_ret = err;
		}
		err = ssv6k_rf_restore(dev);
		if (err) {
			dev_err(dev->dev, "failed to restore RF overrides: %d\n", err);
			if (!rf_ret)
				rf_ret = err;
		}
		if (!rf_ret)
			WRITE_ONCE(dev->rf_initialized, false);
		if (rf_ret && !ret)
			ret = rf_ret;
	}

	/* cleanup_pending also covers an upload that never completed. */
	if (READ_ONCE(dev->firmware_loaded) || READ_ONCE(dev->cleanup_pending)) {
		err = ssv6k_sdio_write_reg(dev, ADR_BRG_SW_RST, 1);
		if (err) {
			dev_err(dev->dev, "failed to reset SSV hardware: %d\n", err);
			if (!ret)
				ret = err;
		} else {
			WRITE_ONCE(dev->firmware_loaded, false);
		}
	}

	if (!ret)
		WRITE_ONCE(dev->cleanup_pending, false);
	return ret;
}

/*
 * Start sequence: program identity, initialize RF, load and verify firmware,
 * perform the reference's initial channel/PHY setup, enable RX interrupts for
 * IQ calibration, then perform the post-IQ PHY/channel setup.
 * dev->lock serializes this sequence with stop and channel changes.
 */
int ssv6k_hw_start(struct ssv6k_dev *dev)
{
	u32 info_size;
	u32 version;
	u8 channel;
	int ret;

	mutex_lock(&dev->lock);
	if (READ_ONCE(dev->removing)) {
		ret = -ECANCELED;
		goto out_unlock;
	}
	if (READ_ONCE(dev->running)) {
		ret = 0;
		goto out_unlock;
	}
	if (READ_ONCE(dev->stop_requested) || READ_ONCE(dev->cleanup_pending) ||
	    READ_ONCE(dev->starting)) {
		ret = READ_ONCE(dev->starting) ? -EBUSY : -ECANCELED;
		goto out_unlock;
	}

	WRITE_ONCE(dev->starting, true);
	/* Do not clear stop_requested: a concurrent stop must remain pending. */
	WRITE_ONCE(dev->cleanup_pending, true);

	ret = ssv6k_hw_write_mac(dev);
	if (ret)
		goto out_error;
	ret = ssv6k_hw_write_bssid(dev);
	if (ret)
		goto out_error;

	ret = ssv6k_sdio_write_reg(dev, ADR_RX_FLOW_DATA,
				   M_ENG_MACRX | (M_ENG_ENCRYPT_SEC << 4) |
				   (M_ENG_HWHCI << 8));
	if (ret)
		goto out_error;
	ret = ssv6k_sdio_write_reg(dev, ADR_RX_FLOW_MNG,
				   M_ENG_MACRX | (M_ENG_HWHCI << 4));
	if (ret)
		goto out_error;
	ret = ssv6k_sdio_write_reg(dev, ADR_RX_FLOW_CTRL,
				   M_ENG_MACRX | (M_ENG_HWHCI << 4));
	if (ret)
		goto out_error;
	ret = ssv6k_sdio_write_reg(dev, ADR_SDIO_MASK, 0xfffe1fff);
	if (ret)
		goto out_error;

	/* Descriptor layout: 80-byte TX header and 36-byte RX header plus
	 * a four-byte PHY trailer. Shifts are from the hardware reference.
	 */
	info_size = TXPB_OFFSET |
		    (SSV6K_TX_DESC_LEN << 8) |
		    (SSV6K_RX_HEADER_LEN << 16) |
		    (0x04 << 24);
	ret = ssv6k_sdio_write_reg(dev, ADR_HCI_TX_RX_INFO_SIZE, info_size);
	if (ret)
		goto out_error;

	if (!dev->chip_identity_valid) {
		ret = ssv6k_rf_read_chip_identity(dev);
		if (ret)
			dev_warn(dev->dev,
				 "chip identity read failed (%d); using generic RF settings\n",
				 ret);
	}
	/* Mark setup as attempted so partial RF failures are cleaned up too. */
	WRITE_ONCE(dev->rf_initialized, true);
	ret = ssv6k_rf_init(dev);
	if (ret)
		goto out_error;

	if (!READ_ONCE(dev->firmware_loaded)) {
		ret = ssv6k_sdio_load_firmware(dev, SSV6K_FIRMWARE_NAME);
		if (ret)
			goto out_error;
	}

	ret = ssv6k_sdio_read_reg(dev, ADR_TX_SEG, &version);
	if (ret)
		goto out_error;
	if (version != ssv_firmware_version) {
		dev_err(dev->dev, "unexpected firmware version %#x (expected %#x)\n",
			version, ssv_firmware_version);
		ret = -EINVAL;
		goto out_error;
	}

	if (READ_ONCE(dev->stop_requested)) {
		ret = -ECANCELED;
		goto out_error;
	}

	/* The reference enables the PHY master bit before initial tuning. */
	ret = ssv6k_hw_enable_phy_master(dev);
	if (ret)
		goto out_error;
	channel = ssv6k_hw_selected_channel(dev);
	ret = ssv6k_rf_set_channel(dev, channel);
	if (ret)
		goto out_error;
	ret = ssv6k_sdio_write_reg(dev, ADR_PHY_EN_1, 0x017e);
	if (ret)
		goto out_error;

	if (READ_ONCE(dev->stop_requested)) {
		ret = -ECANCELED;
		goto out_error;
	}

	/* RX must be active before IQ calibration so its completion event
	 * can be received while mac80211 has not started the device yet.
	 */
	ret = ssv6k_sdio_irq_enable(dev);
	if (ret)
		goto out_error;
	ret = ssv6k_rf_iq_calibrate(dev);
	if (ret)
		goto out_error;

	ret = ssv6k_sdio_write_reg(dev, ADR_PHY_EN_1, 0x217f);
	if (ret)
		goto out_error;
	channel = ssv6k_hw_selected_channel(dev);
	ret = ssv6k_rf_set_channel(dev, channel);
	if (ret)
		goto out_error;

	if (READ_ONCE(dev->stop_requested)) {
		ret = -ECANCELED;
		goto out_error;
	}
	WRITE_ONCE(dev->running, true);
	ssv6k_tx_enable(dev);
	dev_info(dev->dev, "SSV6051 hardware started\n");
	goto out_start_done;

out_error:
	{
		int cleanup_ret = ssv6k_hw_cleanup_locked(dev);

		if (cleanup_ret)
			dev_err(dev->dev, "start cleanup failed: %d\n", cleanup_ret);
		if (!ret)
			ret = cleanup_ret;
	}
out_start_done:
	WRITE_ONCE(dev->starting, false);
	wake_up(&dev->start_wait_q);
out_unlock:
	mutex_unlock(&dev->lock);
	return ret;
}

/*
 * Request cancellation and wait for start to finish before cleanup. A timeout
 * leaves cleanup_pending set so removal cannot free live start state.
 */
int ssv6k_hw_stop(struct ssv6k_dev *dev)
{
	long wait_ret;
	int ret;

	WRITE_ONCE(dev->stop_requested, true);
	WRITE_ONCE(dev->running, false);
	WRITE_ONCE(dev->rx_enabled, false);
	if (READ_ONCE(dev->starting)) {
		ssv6k_iq_set_state(dev, SSV6K_IQ_CALI_FAILED);
		wait_ret = wait_event_timeout(dev->start_wait_q,
			!READ_ONCE(dev->starting), msecs_to_jiffies(5000));
		if (!wait_ret) {
			WRITE_ONCE(dev->cleanup_pending, true);
			dev_err(dev->dev, "timed out waiting for SSV start to stop\n");
			return -ETIMEDOUT;
		}
	}

	mutex_lock(&dev->lock);
	ret = ssv6k_hw_cleanup_locked(dev);
	if (!ret) {
		WRITE_ONCE(dev->cleanup_pending, false);
		WRITE_ONCE(dev->stop_requested, false);
	}
	mutex_unlock(&dev->lock);
	return ret;
}
