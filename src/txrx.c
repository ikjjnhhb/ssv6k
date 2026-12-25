/*
 * Hardware interface copyright (c) 2015 South Silicon Valley Microelectronics Inc.
 * Hardware interface copyright (c) 2015 iComm Corporation
 * Fresh rewrite: SSV6K contributors.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <linux/etherdevice.h>
#include <linux/kernel.h>
#include <linux/unaligned.h>

#include "ssv6k.h"

/* mac80211 AC order is VO, VI, BE, BK; SSV hardware uses the reverse order. */
static const u8 ssv6k_hw_txq[4] = { 3, 2, 1, 0 };
#define SSV6K_TX_QUEUE_LIMIT 64

/* Convert a 2.4 GHz channel number to its center frequency in MHz. */
static u32 ssv6k_channel_frequency(u8 channel)
{
	if (channel == 14)
		return 2484;
	if (channel >= 1 && channel <= 13)
		return 2412 + (channel - 1) * 5;

	/* The supplied configuration defaults to channel 6. */
	return 2437;
}

/* Return the hardware rate, using a supported short-preamble ID when requested. */
static int ssv6k_tx_rate(struct ssv6k_dev *dev, struct sk_buff *skb)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	const struct ieee80211_rate *rate;
	int index = info->control.rates[0].idx;

	if (info->control.rates[0].flags & IEEE80211_TX_RC_MCS)
		return -EOPNOTSUPP;
	if (index < 0)
		index = 0;
	if (index >= dev->band.n_bitrates)
		return -EOPNOTSUPP;

	rate = &dev->rates[index];
	if ((info->control.short_preamble ||
	     (info->control.rates[0].flags &
	      IEEE80211_TX_RC_USE_SHORT_PREAMBLE)) && rate->hw_value_short)
		return rate->hw_value_short;
	return rate->hw_value;
}

/*
 * Build the SSV TX descriptor in front of the 802.11 frame and write it to
 * the selected hardware queue. This function runs in the TX worker, never in
 * mac80211's atomic .tx callback. Error paths return the SKB to mac80211.
 */
int ssv6k_tx_packet(struct ssv6k_dev *dev, struct sk_buff *skb)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct ssv6200_tx_desc desc;
	struct ieee80211_hdr *hdr;
	unsigned int hdrlen;
	bool pushed = false;
	u8 queue;
	int rate;
	int ret = 0;

	if (!READ_ONCE(dev->running) || !READ_ONCE(dev->tx_accepting) ||
	    READ_ONCE(dev->removing) || READ_ONCE(dev->stop_requested)) {
		ret = -ENETDOWN;
		goto err_free;
	}
	if (skb_is_nonlinear(skb)) {
		ret = -EINVAL;
		goto err_free;
	}
	if (skb->len < 10 || skb_headroom(skb) < TXPB_OFFSET) {
		ret = -ENOBUFS;
		goto err_free;
	}
	if (skb->len > 0xffff - SSV6K_TX_DESC_LEN) {
		ret = -E2BIG;
		goto err_free;
	}
	if (info->flags & IEEE80211_TX_CTL_AMPDU) {
		ret = -EOPNOTSUPP;
		goto err_free;
	}

	/* Validate the real header, including short control frames and QoS. */
	hdrlen = ieee80211_get_hdrlen_from_skb(skb);
	if (!hdrlen || hdrlen > skb->len) {
		ret = -EINVAL;
		goto err_free;
	}
	hdr = (struct ieee80211_hdr *)skb->data;
	if ((info->flags & IEEE80211_TX_CTL_ASSIGN_SEQ) &&
	    (ieee80211_is_data(hdr->frame_control) ||
	     ieee80211_is_mgmt(hdr->frame_control))) {
		u16 seq_ctrl = get_unaligned_le16((const u8 *)&hdr->seq_ctrl);

		if (info->flags & IEEE80211_TX_CTL_FIRST_FRAGMENT)
			dev->tx_seq_no = (dev->tx_seq_no + 0x10) & 0xfff0;
		seq_ctrl = (seq_ctrl & IEEE80211_SCTL_FRAG) | dev->tx_seq_no;
		put_unaligned_le16(seq_ctrl, (u8 *)&hdr->seq_ctrl);
	}
	if (ieee80211_has_protected(hdr->frame_control) ||
	    ieee80211_has_order(hdr->frame_control) ||
	    ieee80211_is_rts(hdr->frame_control) ||
	    ieee80211_is_cts(hdr->frame_control) ||
	    get_unaligned_le16((const u8 *)&hdr->duration_id) ||
	    (info->control.rates[0].flags &
	     (IEEE80211_TX_RC_USE_RTS_CTS |
	      IEEE80211_TX_RC_USE_CTS_PROTECT)) ||
	    info->control.use_rts || info->control.use_cts_prot) {
		/* RTS/CTS/NAV, HT, and hardware encryption are not implemented. */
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
		u8 ac = skb_get_queue_mapping(skb);

		if (ac >= ARRAY_SIZE(ssv6k_hw_txq)) {
			ret = -EOPNOTSUPP;
			goto err_free;
		}
		queue = ssv6k_hw_txq[ac];
	}

	skb_push(skb, SSV6K_TX_DESC_LEN);
	pushed = true;
	hdr = (struct ieee80211_hdr *)(skb->data + TXPB_OFFSET);
	memset(&desc, 0, sizeof(desc));

	/* The reference includes the pushed descriptor in this length. */
	desc.len = skb->len;
	desc.c_type = M2_TXREQ;
	desc.f80211 = 1;
	desc.qos = ieee80211_is_data_qos(hdr->frame_control);
	desc.use_4addr = ieee80211_has_a4(hdr->frame_control);
	desc.more_data = ieee80211_has_morefrags(hdr->frame_control);
	desc.stype_b5b4 = (le16_to_cpu(hdr->frame_control) >> 4) & 0x3;
	desc.frag = desc.more_data ||
		((get_unaligned_le16((const u8 *)&hdr->seq_ctrl) & 0xf) != 0);
	desc.tx_burst = desc.frag;
	desc.unicast = !is_multicast_ether_addr(hdr->addr1);
	desc.txq_idx = queue;
	desc.hdr_offset = TXPB_OFFSET;
	desc.hdr_len = hdrlen;
	desc.payload_offset = desc.hdr_offset + desc.hdr_len;
	desc.drate_idx = rate;
	desc.crate_idx = 0;
	desc.wsid = 0x0f;
	if (!desc.unicast)
		desc.ack_policy = 1;
	else if (desc.qos)
		desc.ack_policy =
			(get_unaligned_le16((const u8 *)ieee80211_get_qos_ctl(hdr)) &
			 0x60) >> 5;
	else if (ieee80211_is_ctl(hdr->frame_control))
		desc.ack_policy = 1;
	desc.fCmd = ((queue + M_ENG_TX_EDCA0) << 4) | M_ENG_HWHCI;

	/* Bitfields are written to an aligned local object, not unaligned SKB data. */
	memcpy(skb->data, &desc, sizeof(desc));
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
	ieee80211_tx_status_ni(dev->hw, skb);
	return 0;

err_free:
	if (pushed)
		skb_pull(skb, SSV6K_TX_DESC_LEN);
	ieee80211_free_txskb(dev->hw, skb);
	return ret;
}

/* Enable TX only after the hardware start sequence has completed. */
void ssv6k_tx_enable(struct ssv6k_dev *dev)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->tx_lock, flags);
	if (READ_ONCE(dev->running) && !READ_ONCE(dev->removing) &&
	    !READ_ONCE(dev->stop_requested))
		WRITE_ONCE(dev->tx_accepting, true);
	spin_unlock_irqrestore(&dev->tx_lock, flags);
}

/* The .tx callback is atomic: only validate and enqueue under a spinlock. */
void ssv6k_tx_enqueue(struct ssv6k_dev *dev, struct sk_buff *skb)
{
	unsigned long flags;
	bool accepted = false;

	spin_lock_irqsave(&dev->tx_lock, flags);
	if (READ_ONCE(dev->tx_accepting) && READ_ONCE(dev->running) &&
	    !READ_ONCE(dev->removing) && !READ_ONCE(dev->stop_requested) &&
	    skb_queue_len(&dev->tx_queue) < SSV6K_TX_QUEUE_LIMIT) {
		__skb_queue_tail(&dev->tx_queue, skb);
		/* Schedule before dropping tx_lock so quiesce cannot miss it. */
		schedule_work(&dev->tx_work);
		accepted = true;
	}
	spin_unlock_irqrestore(&dev->tx_lock, flags);

	if (!accepted)
		ieee80211_free_txskb(dev->hw, skb);
}

/* Process queued frames outside atomic context and linearize before parsing. */
void ssv6k_tx_work(struct work_struct *work)
{
	struct ssv6k_dev *dev = container_of(work, struct ssv6k_dev, tx_work);

	for (;;) {
		struct sk_buff *skb;
		unsigned long flags;
		int ret;

		spin_lock_irqsave(&dev->tx_lock, flags);
		skb = __skb_dequeue(&dev->tx_queue);
		spin_unlock_irqrestore(&dev->tx_lock, flags);
		if (!skb)
			break;

		if (!READ_ONCE(dev->running) || !READ_ONCE(dev->tx_accepting) ||
		    READ_ONCE(dev->removing) || READ_ONCE(dev->stop_requested)) {
			ieee80211_free_txskb(dev->hw, skb);
			continue;
		}

		ret = skb_linearize(skb);
		if (ret) {
			ieee80211_free_txskb(dev->hw, skb);
			continue;
		}
		ssv6k_tx_packet(dev, skb);
	}
}

/* Stop producers, wait for the worker, and release every queued SKB. */
void ssv6k_tx_quiesce(struct ssv6k_dev *dev)
{
	struct sk_buff *skb;
	unsigned long flags;

	spin_lock_irqsave(&dev->tx_lock, flags);
	WRITE_ONCE(dev->tx_accepting, false);
	spin_unlock_irqrestore(&dev->tx_lock, flags);

	cancel_work_sync(&dev->tx_work);

	for (;;) {
		spin_lock_irqsave(&dev->tx_lock, flags);
		skb = __skb_dequeue(&dev->tx_queue);
		spin_unlock_irqrestore(&dev->tx_lock, flags);
		if (!skb)
			break;
		ieee80211_free_txskb(dev->hw, skb);
	}
}

/*
 * Host events are control messages, not 802.11 frames. Handle IQ completion
 * here and consume the event without reading beyond its validated length.
 */
static void ssv6k_rx_host_event(struct ssv6k_dev *dev, struct sk_buff *skb)
{
	struct cfg_host_event *event = (struct cfg_host_event *)skb->data;
	unsigned long flags;
	u32 payload_len;
	bool wake = false;

	if (skb->len < sizeof(*event)) {
		dev_warn_ratelimited(dev->dev, "short SSV host event\n");
		goto out_free;
	}

	payload_len = skb->len - sizeof(*event);
	if (event->len && event->len != skb->len && event->len != payload_len) {
		dev_warn_ratelimited(dev->dev,
				     "inconsistent SSV host event length: %u, skb %u\n",
				     event->len, skb->len);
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
 * Distinguish host events from RX frames, validate descriptor and 802.11
 * lengths, then remove the SSV header and trailer before mac80211 delivery.
 */
static void ssv6k_rx_process(struct ssv6k_dev *dev, struct sk_buff *skb)
{
	struct ssv6200_rx_desc *desc;
	struct ssv6200_rxphy_info *phy;
	struct ssv6200_rxphy_info_padding *trailer;
	struct ssv6200_rxphy_info_padding trailer_copy;
	struct ieee80211_rx_status *status;
	u32 mactime;
	u8 rate_idx_hw;
	unsigned int hdrlen;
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
	if (!READ_ONCE(dev->running))
		goto err_free;

	/* Only the expected 802.11 RX descriptor is delivered as a frame. */
	if ((desc->c_type != M0_RXEVENT && desc->c_type != M2_RXEVENT) ||
	    !desc->f80211 || desc->len > skb->len) {
		dev_warn_ratelimited(dev->dev, "invalid SSV RX descriptor\n");
		goto err_free;
	}
	if (skb->len < SSV6K_RX_HEADER_LEN + SSV6K_RX_TRAILER_LEN + 10)
		goto err_free;

	phy = (struct ssv6200_rxphy_info *)(skb->data + sizeof(*desc));
	trailer = (struct ssv6200_rxphy_info_padding *)
		(skb->data + skb->len - sizeof(*trailer));
	/* The trailer can be unaligned when the packet length is not a multiple of 4. */
	memcpy(&trailer_copy, trailer, sizeof(trailer_copy));
	mactime = get_unaligned_le32(skb->data + 28);
	rate_idx_hw = desc->rate_idx;
	status = IEEE80211_SKB_RXCB(skb);
	memset(status, 0, sizeof(*status));

	if (dev->hw->conf.chandef.chan) {
		status->band = dev->hw->conf.chandef.chan->band;
		status->freq = dev->hw->conf.chandef.chan->center_freq;
	} else {
		status->band = NL80211_BAND_2GHZ;
		status->freq = ssv6k_channel_frequency(READ_ONCE(dev->channel));
	}
	status->encoding = RX_ENC_LEGACY;
	/* The reference takes mactime from RX header offset 28. */
	status->mactime = mactime;
	status->antenna = 1;
	/* TODO: replace this heuristic with the reference RSSI/rate calculation. */
	signal = -(trailer_copy.rpci ? trailer_copy.rpci : phy->rpci);
	status->signal = max_t(int, signal, -128);
	for (i = 0; i < dev->band.n_bitrates; i++) {
		bool short_match = dev->rates[i].hw_value_short &&
			dev->rates[i].hw_value_short == rate_idx_hw;

		if (dev->rates[i].hw_value == rate_idx_hw || short_match) {
			status->rate_idx = i;
			rate_idx = i;
			if (short_match)
				status->enc_flags |= RX_ENC_FLAG_SHORTPRE;
			break;
		}
	}
	if (rate_idx < 0)
		goto err_free;

	skb_pull(skb, SSV6K_RX_HEADER_LEN);
	skb_trim(skb, skb->len - SSV6K_RX_TRAILER_LEN);
	/* Revalidate after removing SSV metadata; short ACK/CTS frames are valid. */
	hdrlen = ieee80211_get_hdrlen_from_skb(skb);
	if (!hdrlen || hdrlen > skb->len)
		goto err_free;
	ieee80211_rx_irqsafe(dev->hw, skb);
	return;

err_free:
	dev_kfree_skb_any(skb);
}

void ssv6k_rx_schedule(struct ssv6k_dev *dev)
{
	if (READ_ONCE(dev->rx_enabled))
		schedule_work(&dev->rx_work);
}

/* The SDIO ISR schedules this work; packet processing happens in process context. */
void ssv6k_rx_work(struct work_struct *work)
{
	struct ssv6k_dev *dev = container_of(work, struct ssv6k_dev, rx_work);
	unsigned int invalid_packets = 0;

	while (READ_ONCE(dev->rx_enabled)) {
		struct sk_buff *skb;
		int ret = ssv6k_sdio_read_packet(dev, &skb);

		if (ret == -ENODATA)
			break;
		if (ret == -EAGAIN) {
			/* A drained bad packet must not cause an endless RX loop. */
			if (++invalid_packets >= 16) {
				dev_err(dev->dev, "too many invalid RX packets\n");
				break;
			}
			continue;
		}
		invalid_packets = 0;
		if (ret) {
			dev_err_ratelimited(dev->dev, "RX packet read failed: %d\n",
					    ret);
			break;
		}
		ssv6k_rx_process(dev, skb);
	}
}
