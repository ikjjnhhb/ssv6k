/*
 * Hardware interface copyright (c) 2015 South Silicon Valley Microelectronics Inc.
 * Hardware interface copyright (c) 2015 iComm Corporation
 * Fresh rewrite: SSV6K contributors.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <linux/etherdevice.h>

#include "ssv6k.h"

/* 2.4 GHz center frequencies, indexed by channel number minus one. */
static const u16 ssv6k_frequencies[14] = {
	2412, 2417, 2422, 2427, 2432, 2437, 2442,
	2447, 2452, 2457, 2462, 2467, 2472, 2484
};

/* Legacy rates in mac80211 units, with the corresponding SSV rate IDs. */
static const struct ieee80211_rate ssv6k_rate_template[12] = {
	{ .bitrate = 10, .hw_value = 0x00, .hw_value_short = 0x00 },
	{ .bitrate = 20, .hw_value = 0x01, .hw_value_short = 0x04,
	  .flags = IEEE80211_RATE_SHORT_PREAMBLE },
	{ .bitrate = 55, .hw_value = 0x02, .hw_value_short = 0x05,
	  .flags = IEEE80211_RATE_SHORT_PREAMBLE },
	{ .bitrate = 110, .hw_value = 0x03, .hw_value_short = 0x06,
	  .flags = IEEE80211_RATE_SHORT_PREAMBLE },
	{ .bitrate = 60, .hw_value = 0x07 },
	{ .bitrate = 90, .hw_value = 0x08 },
	{ .bitrate = 120, .hw_value = 0x09 },
	{ .bitrate = 180, .hw_value = 0x0a },
	{ .bitrate = 240, .hw_value = 0x0b },
	{ .bitrate = 360, .hw_value = 0x0c },
	{ .bitrate = 480, .hw_value = 0x0d },
	{ .bitrate = 540, .hw_value = 0x0e },
};

/* mac80211 lifecycle callbacks delegate hardware work to hw.c. */
static int ssv6k_op_start(struct ieee80211_hw *hw)
{
	return ssv6k_hw_start(hw->priv);
}

static void ssv6k_op_stop(struct ieee80211_hw *hw, bool suspend)
{
	struct ssv6k_dev *dev = hw->priv;
	int ret;

	(void)suspend;
	ret = ssv6k_hw_stop(dev);
	if (ret)
		dev_err(dev->dev, "SSV hardware stop failed: %d\n", ret);
}

static int ssv6k_op_add_interface(struct ieee80211_hw *hw,
				  struct ieee80211_vif *vif)
{
	struct ssv6k_dev *dev = hw->priv;

	if (READ_ONCE(dev->removing))
		return -ENODEV;
	if (vif->type != NL80211_IFTYPE_STATION)
		return -EOPNOTSUPP;
	return 0;
}

static void ssv6k_op_remove_interface(struct ieee80211_hw *hw,
				      struct ieee80211_vif *vif)
{
	(void)hw;
	(void)vif;
}

/* Apply a channel change immediately only while the hardware is running. */
static int ssv6k_op_config(struct ieee80211_hw *hw, int radio_idx, u32 changed)
{
	struct ssv6k_dev *dev = hw->priv;
	int channel;
	int ret = 0;

	(void)radio_idx;
	if (!(changed & IEEE80211_CONF_CHANGE_CHANNEL))
		return 0;
	if (!hw->conf.chandef.chan)
		return -EINVAL;
	channel = hw->conf.chandef.chan->hw_value;
	if (channel < 1 || channel > 14)
		return -EINVAL;

	mutex_lock(&dev->lock);
	if (READ_ONCE(dev->removing) || READ_ONCE(dev->stop_requested)) {
		mutex_unlock(&dev->lock);
		return -ECANCELED;
	}
	if (!READ_ONCE(dev->running) && READ_ONCE(dev->cleanup_pending)) {
		mutex_unlock(&dev->lock);
		return -EBUSY;
	}
	if (READ_ONCE(dev->running))
		ret = ssv6k_rf_set_channel(dev, channel);
	else
		dev->channel = channel;
	mutex_unlock(&dev->lock);
	return ret;
}

static void ssv6k_op_bss_info_changed(struct ieee80211_hw *hw,
				      struct ieee80211_vif *vif,
				      struct ieee80211_bss_conf *info,
				      u64 changed)
{
	struct ssv6k_dev *dev = hw->priv;
	int ret;

	(void)vif;
	if (!(changed & BSS_CHANGED_BSSID))
		return;

	ret = ssv6k_hw_set_bssid(dev, info->bssid);
	if (ret)
		dev_err(dev->dev, "failed to program BSSID: %d\n", ret);
}

/* Hardware encryption is not implemented, so reject key installation. */
static int ssv6k_op_set_key(struct ieee80211_hw *hw, enum set_key_cmd cmd,
			    struct ieee80211_vif *vif, struct ieee80211_sta *sta,
			    struct ieee80211_key_conf *key)
{
	(void)hw;
	(void)cmd;
	(void)vif;
	(void)sta;
	(void)key;
	return -EOPNOTSUPP;
}

/* mac80211 hands each frame to the TX path, which consumes the SKB. */
static void ssv6k_op_tx(struct ieee80211_hw *hw,
			struct ieee80211_tx_control *control,
			struct sk_buff *skb)
{
	(void)control;
	/* The mac80211 callback is atomic; the worker performs all I/O. */
	ssv6k_tx_enqueue(hw->priv, skb);
}

const struct ieee80211_ops ssv6k_mac_ops = {
	.tx = ssv6k_op_tx,
	.start = ssv6k_op_start,
	.stop = ssv6k_op_stop,
	.add_interface = ssv6k_op_add_interface,
	.remove_interface = ssv6k_op_remove_interface,
	.config = ssv6k_op_config,
	.bss_info_changed = ssv6k_op_bss_info_changed,
	.set_key = ssv6k_op_set_key,
};

/* Build the supported band and register a station-only mac80211 device. */
int ssv6k_mac_register(struct ssv6k_dev *dev)
{
	struct ieee80211_hw *hw = dev->hw;
	int i;
	int ret;

	if (is_valid_ether_addr(hw->wiphy->perm_addr)) {
		ether_addr_copy(dev->mac_addr, hw->wiphy->perm_addr);
	} else {
		eth_random_addr(dev->mac_addr);
		dev_warn(dev->dev, "no permanent MAC address; using a local one\n");
	}
	SET_IEEE80211_PERM_ADDR(hw, dev->mac_addr);

	for (i = 0; i < ARRAY_SIZE(dev->channels); i++) {
		dev->channels[i].band = NL80211_BAND_2GHZ;
		dev->channels[i].center_freq = ssv6k_frequencies[i];
		dev->channels[i].hw_value = i + 1;
		dev->channels[i].max_power = 20;
	}
	memcpy(dev->rates, ssv6k_rate_template, sizeof(dev->rates));

	dev->band.band = NL80211_BAND_2GHZ;
	dev->band.channels = dev->channels;
	dev->band.n_channels = ARRAY_SIZE(dev->channels);
	dev->band.bitrates = dev->rates;
	dev->band.n_bitrates = ARRAY_SIZE(dev->rates);
	hw->wiphy->bands[NL80211_BAND_2GHZ] = &dev->band;
	hw->wiphy->interface_modes = BIT(NL80211_IFTYPE_STATION);
	/* Current station-mode limits: four queues, one rate, one retry. */
	hw->queues = 4;
	hw->max_rates = 1;
	hw->max_rate_tries = 1;
	hw->max_listen_interval = 1;
	hw->extra_tx_headroom = TXPB_OFFSET;
	/* The supplied configuration defaults to channel 6. */
	dev->channel = 6;

	ret = ieee80211_register_hw(hw);
	if (ret)
		return ret;
	dev->mac_registered = true;
	return 0;
}

void ssv6k_mac_unregister(struct ssv6k_dev *dev)
{
	if (!dev->mac_registered)
		return;
	ieee80211_unregister_hw(dev->hw);
	dev->mac_registered = false;
}
