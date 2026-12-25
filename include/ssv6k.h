/*
 * Hardware interface copyright (c) 2015 South Silicon Valley Microelectronics Inc.
 * Hardware interface copyright (c) 2015 iComm Corporation
 * Fresh rewrite: SSV6K contributors.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef SSV6K_H
#define SSV6K_H

/*
 * Shared device state and interfaces between the SDIO, hardware, RF,
 * mac80211, and packet paths.
 *
 * dev->lock serializes hardware lifecycle and channel changes. The RX
 * workqueue processes packets outside the SDIO interrupt context, while
 * iq_lock protects calibration state shared with the interrupt handler.
 */
#include <linux/etherdevice.h>
#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <linux/wait.h>
#include <linux/mmc/sdio_func.h>
#include <net/mac80211.h>

#include "sdio_def.h"
#include "ssv6200_common.h"
#include "ssv6200_reg.h"

#define SSV6K_VENDOR_ID 0x3030
#define SSV6K_DEVICE_ID 0x3030
#define SSV6K_FIRMWARE_NAME "ssv6051-sw.bin"
#define SSV6K_SDIO_BLOCK_SIZE 128
#define SSV6K_MAX_RX_SIZE 4096
#define SSV6K_RX_HEADER_LEN \
	(sizeof(struct ssv6200_rx_desc) + sizeof(struct ssv6200_rxphy_info))
#define SSV6K_RX_TRAILER_LEN sizeof(struct ssv6200_rxphy_info_padding)
#define SSV6K_TX_DESC_LEN sizeof(struct ssv6200_tx_desc)
#define SSV6K_RF_MAX_SAVED_REGS 3

enum ssv6k_iq_cali_state {
	SSV6K_IQ_CALI_RUNNING = 0,
	SSV6K_IQ_CALI_OK,
	SSV6K_IQ_CALI_FAILED,
};

struct ssv6k_dev {
	struct sdio_func *func;
	struct ieee80211_hw *hw;
	struct device *dev;
	struct mutex lock;
	struct work_struct rx_work;
	struct work_struct tx_work;
	struct sk_buff_head tx_queue;
	spinlock_t tx_lock;
	wait_queue_head_t fw_wait_q;
	wait_queue_head_t start_wait_q;
	wait_queue_head_t irq_wait_q;
	atomic_t irq_handling;
	spinlock_t iq_lock;
	u32 iq_cali_done;

	u32 ioport_data;
	u32 ioport_reg;
	u32 reg_pair[2] __aligned(4);
	u8 mac_addr[ETH_ALEN];
	u8 bssid[ETH_ALEN];
	u8 channel;
	u16 tx_seq_no; /* Updated only by the single TX worker. */
	u32 chip_identity;
	u32 rf_saved_regs[SSV6K_RF_MAX_SAVED_REGS];
	u8 rf_saved_count;
	bool chip_identity_valid;
	bool rf_override_active;
	bool rf_initialized;
	bool starting;
	bool stop_requested;
	bool removing;
	bool cleanup_pending;
	bool running;
	bool firmware_loaded;
	bool mac_registered;
	bool irq_enabled;
	bool rx_enabled;
	bool tx_accepting;

	struct ieee80211_supported_band band;
	struct ieee80211_channel channels[14];
	struct ieee80211_rate rates[12];
};

extern const struct ieee80211_ops ssv6k_mac_ops;

int ssv6k_sdio_register(void);
void ssv6k_sdio_unregister(void);
int ssv6k_sdio_read_reg(struct ssv6k_dev *dev, u32 addr, u32 *value);
int ssv6k_sdio_write_reg(struct ssv6k_dev *dev, u32 addr, u32 value);
int ssv6k_sdio_read_packet(struct ssv6k_dev *dev, struct sk_buff **skb);
int ssv6k_sdio_write_packet(struct ssv6k_dev *dev, struct sk_buff *skb,
			    u8 queue);
int ssv6k_sdio_load_firmware(struct ssv6k_dev *dev, const char *name);
int ssv6k_sdio_irq_enable(struct ssv6k_dev *dev);
int ssv6k_sdio_irq_disable(struct ssv6k_dev *dev);
void ssv6k_rx_schedule(struct ssv6k_dev *dev);

int ssv6k_hw_init(struct ssv6k_dev *dev);
int ssv6k_hw_start(struct ssv6k_dev *dev);
int ssv6k_hw_stop(struct ssv6k_dev *dev);
int ssv6k_hw_set_bssid(struct ssv6k_dev *dev, const u8 *bssid);

int ssv6k_rf_read_chip_identity(struct ssv6k_dev *dev);
int ssv6k_rf_init(struct ssv6k_dev *dev);
int ssv6k_rf_disable(struct ssv6k_dev *dev);
int ssv6k_rf_iq_calibrate(struct ssv6k_dev *dev);
void ssv6k_iq_set_state(struct ssv6k_dev *dev, u32 state);
int ssv6k_rf_restore(struct ssv6k_dev *dev);
int ssv6k_rf_set_channel(struct ssv6k_dev *dev, u8 channel);

int ssv6k_mac_register(struct ssv6k_dev *dev);
void ssv6k_mac_unregister(struct ssv6k_dev *dev);

int ssv6k_tx_packet(struct ssv6k_dev *dev, struct sk_buff *skb);
void ssv6k_tx_enable(struct ssv6k_dev *dev);
void ssv6k_tx_enqueue(struct ssv6k_dev *dev, struct sk_buff *skb);
void ssv6k_tx_work(struct work_struct *work);
void ssv6k_tx_quiesce(struct ssv6k_dev *dev);
void ssv6k_rx_work(struct work_struct *work);

#endif
