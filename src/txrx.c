/*
 * Hardware interface copyright (c) 2015 South Silicon Valley Microelectronics Inc.
 * Hardware interface copyright (c) 2015 iComm Corporation
 * Fresh rewrite: SSV6K contributors.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <linux/etherdevice.h>

#include "ssv6k.h"

/* mac80211 AC order is VO, VI, BE, BK; SSV hardware uses the reverse order. */
static const u8 ssv6k_hw_txq[4] = { 3, 2, 1, 0 };

static int ssv6k_tx_rate(struct ssv6k_dev *dev, struct sk_buff *skb)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	int index = info->control.rates[0].idx;

	if (info->control.rates[0].flags & IEEE80211_TX_RC_MCS)
		return -EOPNOTSUPP;
	if (index < 0)
		index = 0;
	if (index >= dev->band.n_bitrates)
		return -EOPNOTSUPP;
	return dev->rates[index].hw_value;
}

/*
 * Build the SSV TX descriptor in front of the 802.11 frame and write it to
 * the selected hardware queue. Error paths return the SKB to mac80211.
 */
int ssv6k_tx_packet(struct ssv6k_dev *dev, struct sk_buff *skb)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct ssv6200_tx_desc *desc;
	struct ieee80211_hdr *hdr;
	bool pushed = false;
	u8 queue;
	int rate;
	int ret = 0;

	if (!dev->running) {
		ret = -ENETDOWN;
		goto err_free;
	}
	if (skb->len < sizeof(*hdr) || skb_headroom(skb) < TXPB_OFFSET) {
		ret = -ENOBUFS;
		goto err_free;
	}
	if (info->flags & IEEE80211_TX_CTL_AMPDU) {
		ret = -EOPNOTSUPP;
		goto err_free;
	}

	hdr = (struct ieee80211_hdr *)skb->data;
	if (ieee80211_has_protected(hdr->frame_control)) {
		ret = -EOPNOTSUPP;
		goto err_free;
	}
	rate = ssv6k_tx_rate(dev, skb);
	if (rate < 0) {
		ret = rate;
		goto err_free;
	}

	if (ieee80211_is_mgmt(hdr->frame_control) ||
	    ieee80211_is_nullfunc(hdr->frame_control) ||
	    ieee80211_is_qos_nullfunc(hdr->frame_control)) {
		queue = 4; /* SSV management queue */
	} else {
		u8 ac = skb_get_queue_mapping(skb) & 0x3;

		queue = ssv6k_hw_txq[ac];
	}

	skb_push(skb, SSV6K_TX_DESC_LEN);
	pushed = true;
	desc = (struct ssv6200_tx_desc *)skb->data;
	hdr = (struct ieee80211_hdr *)(skb->data + TXPB_OFFSET);
	memset(desc, 0, sizeof(*desc));

	desc->len = skb->len;
	desc->c_type = M2_TXREQ;
	desc->f80211 = 1;
	desc->qos = ieee80211_is_data_qos(hdr->frame_control);
	desc->use_4addr = ieee80211_has_a4(hdr->frame_control);
	desc->more_data = ieee80211_has_morefrags(hdr->frame_control);
	desc->stype_b5b4 = (le16_to_cpu(hdr->frame_control) >> 4) & 0x3;
	desc->frag = desc->more_data ||
		((le16_to_cpu(hdr->seq_ctrl) & 0xf) != 0);
	desc->tx_burst = desc->frag;
	desc->unicast = !is_multicast_ether_addr(hdr->addr1);
	desc->txq_idx = queue;
	desc->hdr_offset = TXPB_OFFSET;
	desc->hdr_len = ieee80211_hdrlen(hdr->frame_control);
	desc->payload_offset = desc->hdr_offset + desc->hdr_len;
	desc->drate_idx = rate;
	desc->crate_idx = 0;
	desc->wsid = 0x0f;
	if (!desc->unicast)
		desc->ack_policy = 1;
	else if (desc->qos)
		desc->ack_policy =
			(le16_to_cpu(*ieee80211_get_qos_ctl(hdr)) & 0x60) >> 5;
	else if (ieee80211_is_ctl(hdr->frame_control))
		desc->ack_policy = 1;
	desc->fCmd = ((queue + M_ENG_TX_EDCA0) << 4) | M_ENG_HWHCI;

	ret = ssv6k_sdio_write_packet(dev, skb, queue);
	skb_pull(skb, SSV6K_TX_DESC_LEN);
	pushed = false;
	if (ret)
		goto err_free;

	/* A successful SDIO write is not a wireless ACK. Hardware TX-done
	 * event handling is not implemented yet, so report no ACK here.
	 */
	ieee80211_tx_info_clear_status(info);
	info->status.rates[0].count = 1;
	ieee80211_tx_status_irqsafe(dev->hw, skb);
	return 0;

err_free:
	if (pushed)
		skb_pull(skb, SSV6K_TX_DESC_LEN);
	ieee80211_free_txskb(dev->hw, skb);
	return ret;
}

/*
 * Host events are control messages, not 802.11 frames. Handle IQ completion
 * here and consume the event without reading beyond its validated length.
 */
static void ssv6k_rx_host_event(struct ssv6k_dev *dev, struct sk_buff *skb)
{
	struct cfg_host_event *event = (struct cfg_host_event *)skb->data;
	unsigned long flags;
	bool wake = false;

	if (skb->len < sizeof(*event)) {
		dev_warn_ratelimited(dev->dev, "short SSV host event\n");
		goto out_free;
	}

	spin_lock_irqsave(&dev->iq_lock, flags);
	if (event->h_event == SOC_EVT_TXLOOPBK_RESULT &&
	    dev->iq_cali_done == SSV6K_IQ_CALI_RUNNING) {
		dev->iq_cali_done = event->evt_seq_no == SSV6XXX_STATE_OK ?
			SSV6K_IQ_CALI_OK : SSV6K_IQ_CALI_FAILED;
		wake = true;
	}
	spin_unlock_irqrestore(&dev->iq_lock, flags);
	if (wake)
		wake_up_interruptible(&dev->fw_wait_q);

	/* Rate-control and AMPDU events need additional payload handling.
	 * Consume the event safely for now instead of treating it as an
	 * 802.11 frame or reading beyond a short packet.
	 */
	dev_dbg(dev->dev, "SSV host event %u, sequence %u, length %u\n",
		event->h_event, event->evt_seq_no, event->len);

out_free:
	dev_kfree_skb_any(skb);
}

/*
 * Distinguish host events from RX frames, validate lengths, then remove the
 * SSV header and trailer before passing the frame to mac80211.
 */
static void ssv6k_rx_process(struct ssv6k_dev *dev, struct sk_buff *skb)
{
	struct ssv6200_rx_desc *desc;
	struct ssv6200_rxphy_info *phy;
	struct ssv6200_rxphy_info_padding *trailer;
	struct ieee80211_rx_status *status;
	int signal;
	int rate_idx = -1;
	int i;

	if (skb->len < sizeof(u32))
		goto err_free;

	desc = (struct ssv6200_rx_desc *)skb->data;
	if (desc->c_type == HOST_EVENT) {
		ssv6k_rx_host_event(dev, skb);
		return;
	}
	if (!dev->running)
		goto err_free;

	if (skb->len < SSV6K_RX_HEADER_LEN + SSV6K_RX_TRAILER_LEN +
			sizeof(struct ieee80211_hdr))
		goto err_free;

	phy = (struct ssv6200_rxphy_info *)(skb->data + sizeof(*desc));
	trailer = (struct ssv6200_rxphy_info_padding *)
		(skb->data + skb->len - sizeof(*trailer));
	status = IEEE80211_SKB_RXCB(skb);
	memset(status, 0, sizeof(*status));

	if (dev->hw->conf.chandef.chan) {
		status->band = dev->hw->conf.chandef.chan->band;
		status->freq = dev->hw->conf.chandef.chan->center_freq;
	} else {
		status->band = NL80211_BAND_2GHZ;
		status->freq = 2412;
	}
	status->encoding = RX_ENC_LEGACY;
	status->antenna = 0;
	signal = -(trailer->rpci ? trailer->rpci : phy->rpci);
	status->signal = max_t(int, signal, -128);
	for (i = 0; i < dev->band.n_bitrates; i++) {
		if (dev->rates[i].hw_value == desc->rate_idx ||
		    (dev->rates[i].hw_value_short &&
		     dev->rates[i].hw_value_short == desc->rate_idx)) {
			status->rate_idx = i;
			rate_idx = i;
			if (dev->rates[i].hw_value_short == desc->rate_idx)
				status->enc_flags |= RX_ENC_FLAG_SHORTPRE;
			break;
		}
	}
	if (rate_idx < 0)
		goto err_free;

	skb_pull(skb, SSV6K_RX_HEADER_LEN);
	skb_trim(skb, skb->len - SSV6K_RX_TRAILER_LEN);
	ieee80211_rx_irqsafe(dev->hw, skb);
	return;

err_free:
	dev_kfree_skb_any(skb);
}

void ssv6k_rx_schedule(struct ssv6k_dev *dev)
{
	if (dev->rx_enabled)
		schedule_work(&dev->rx_work);
}

/* The SDIO ISR schedules this work; packet processing happens in process context. */
void ssv6k_rx_work(struct work_struct *work)
{
	struct ssv6k_dev *dev = container_of(work, struct ssv6k_dev, rx_work);

	while (dev->rx_enabled) {
		struct sk_buff *skb;
		int ret = ssv6k_sdio_read_packet(dev, &skb);

		if (ret == -ENODATA)
			break;
		if (ret) {
			dev_err_ratelimited(dev->dev, "RX packet read failed: %d\n",
					    ret);
			break;
		}
		ssv6k_rx_process(dev, skb);
	}
}
