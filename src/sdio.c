/*
 * Hardware interface copyright (c) 2015 South Silicon Valley Microelectronics Inc.
 * Hardware interface copyright (c) 2015 iComm Corporation
 * Fresh rewrite: SSV6K contributors.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/firmware.h>
#include <linux/kernel.h>
#include <linux/netdevice.h>
#include <linux/slab.h>
#include <linux/mmc/sdio.h>

#include "ssv6k.h"

#define SSV6K_FW_BLOCK_SIZE 1024
#define SSV6K_FW_CHECKSUM_INIT 0x12345678
#define SSV6K_FW_STATUS_MASK 0x00ff0000
#define SSV6K_SRAM_ADDR_REG 0xc0000860

/* SDIO interrupt mask bits are active low: clear RX and resource-low. */
#define SSV6K_SDIO_INT_MASK_ENABLE 0x7e
#define SSV6K_SDIO_INT_MASK_ALL 0xff
#define SSV6K_SDIO_INT_TRIGGER 0x02

static const struct sdio_device_id ssv6k_sdio_ids[] = {
	{ SDIO_DEVICE(SSV6K_VENDOR_ID, SSV6K_DEVICE_ID) },
	{ }
};
MODULE_DEVICE_TABLE(sdio, ssv6k_sdio_ids);

static u32 ssv6k_get_le32(const u8 *p)
{
	return (u32)p[0] | ((u32)p[1] << 8) |
	       ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

/* Register reads use the SDIO I/O ports with the host claimed. */
int ssv6k_sdio_read_reg(struct ssv6k_dev *dev, u32 addr, u32 *value)
{
	struct sdio_func *func = dev->func;
	u32 data;
	int ret = 0;

	if (!value)
		return -EINVAL;

	sdio_claim_host(func);
	sdio_writel(func, addr, dev->ioport_reg, &ret);
	if (!ret) {
		data = sdio_readl(func, dev->ioport_reg, &ret);
		if (!ret)
			*value = data;
	}
	sdio_release_host(func);
	return ret;
}

/* Write an address/data pair through the SDIO register port. */
int ssv6k_sdio_write_reg(struct ssv6k_dev *dev, u32 addr, u32 value)
{
	struct sdio_func *func = dev->func;
	int ret;

	/* The register port expects an address/data pair in one transfer. */
	sdio_claim_host(func);
	dev->reg_pair[0] = addr;
	dev->reg_pair[1] = value;
	ret = sdio_memcpy_toio(func, dev->ioport_reg, dev->reg_pair,
			       sizeof(dev->reg_pair));
	sdio_release_host(func);
	return ret;
}

/* Select an SRAM address, then write data while the host is claimed. */
static int ssv6k_sdio_write_sram_locked(struct ssv6k_dev *dev, u32 addr,
					u8 *data, size_t size)
{
	struct sdio_func *func = dev->func;
	int ret;

	dev->reg_pair[0] = SSV6K_SRAM_ADDR_REG;
	dev->reg_pair[1] = addr;
	ret = sdio_memcpy_toio(func, dev->ioport_reg, dev->reg_pair,
			       sizeof(dev->reg_pair));
	if (ret)
		return ret;

	sdio_writeb(func, 0x2, REG_Fn1_STATUS, &ret);
	if (ret)
		return ret;

	ret = sdio_memcpy_toio(func, dev->ioport_data, data, size);
	if (ret)
		return ret;

	sdio_writeb(func, 0, REG_Fn1_STATUS, &ret);
	return ret;
}

static int ssv6k_sdio_write_sram(struct ssv6k_dev *dev, u32 addr,
				 u8 *data, size_t size)
{
	int ret;

	sdio_claim_host(dev->func);
	ret = ssv6k_sdio_write_sram_locked(dev, addr, data, size);
	sdio_release_host(dev->func);
	return ret;
}

/* Validate the card-provided length and copy the packet into an SKB. */
int ssv6k_sdio_read_packet(struct ssv6k_dev *dev, struct sk_buff **out_skb)
{
	struct sdio_func *func = dev->func;
	struct sk_buff *skb;
	size_t len;
	int ret = 0;

	if (!out_skb)
		return -EINVAL;
	*out_skb = NULL;

	/* Allocate before claiming the host because allocation may sleep. */
	skb = alloc_skb(SSV6K_MAX_RX_SIZE + 256 + NET_SKB_PAD + NET_IP_ALIGN,
			GFP_KERNEL);
	if (!skb)
		return -ENOMEM;
	skb_reserve(skb, NET_SKB_PAD + NET_IP_ALIGN);

	sdio_claim_host(func);
	len = sdio_readb(func, REG_CARD_PKT_LEN_0, &ret);
	if (ret)
		goto out_free;
	len |= (size_t)sdio_readb(func, REG_CARD_PKT_LEN_1, &ret) << 8;
	if (ret)
		goto out_free;
	if (!len) {
		ret = -ENODATA;
		goto out_free;
	}
	/* Host events can be shorter than a normal RX frame.  The common
	 * four-byte header is enough here; ssv6k_rx_process() validates the
	 * event-specific and 802.11 layouts before using them.
	 */
	if (len > SSV6K_MAX_RX_SIZE || len < sizeof(u32)) {
		ret = -EIO;
		goto out_free;
	}

	ret = sdio_memcpy_fromio(func, skb->data, dev->ioport_data,
				 sdio_align_size(func, len));
	if (ret)
		goto out_free;
	skb_put(skb, len);
	*out_skb = skb;

out_free:
	sdio_release_host(func);
	if (ret)
		dev_kfree_skb_any(skb);
	return ret;
}

/* Copy to an aligned buffer because SDIO transfers may require padding. */
int ssv6k_sdio_write_packet(struct ssv6k_dev *dev, struct sk_buff *skb,
			    u8 queue)
{
	struct sdio_func *func = dev->func;
	u8 *buffer;
	size_t len = skb->len;
	size_t aligned_len;
	int ret;

	(void)queue;
	if (!len)
		return -EINVAL;

	aligned_len = sdio_align_size(func, len);
	buffer = kmalloc(aligned_len, GFP_KERNEL);
	if (!buffer)
		return -ENOMEM;
	memcpy(buffer, skb->data, len);
	if (aligned_len > len)
		memset(buffer + len, 0, aligned_len - len);

	sdio_claim_host(func);
	ret = sdio_memcpy_toio(func, dev->ioport_data, buffer, aligned_len);
	sdio_release_host(func);
	kfree(buffer);
	return ret;
}

/*
 * Experimental firmware loader. This newly written uploader is not an exact
 * copy of the reference: chunking and checksum-error behavior differ and
 * require validation on the actual hardware.
 */
static int ssv6k_sdio_upload_firmware(struct ssv6k_dev *dev,
				      const struct firmware *fw)
{
	u8 *block;
	u32 checksum = SSV6K_FW_CHECKSUM_INIT;
	u32 sram_ptr = 0;
	u32 block_count = 0;
	size_t offset = 0;
	u32 status;
	int ret;
	int reset_ret;

	block = kzalloc(SSV6K_FW_BLOCK_SIZE, GFP_KERNEL);
	if (!block)
		return -ENOMEM;

	ret = ssv6k_sdio_write_reg(dev, ADR_BRG_SW_RST, 0);
	if (ret)
		goto out_free;
	ret = ssv6k_sdio_write_reg(dev, ADR_BOOT, 1);
	if (ret)
		goto out_reset;
	ret = ssv6k_sdio_read_reg(dev, ADR_PLATFORM_CLOCK_ENABLE, &status);
	if (ret)
		goto out_reset;
	ret = ssv6k_sdio_write_reg(dev, ADR_PLATFORM_CLOCK_ENABLE,
				   status | BIT(2));
	if (ret)
		goto out_reset;

	while (offset < fw->size) {
		size_t chunk = fw->size - offset;
		size_t i;

		if (chunk > SSV6K_FW_BLOCK_SIZE)
			chunk = SSV6K_FW_BLOCK_SIZE;
		memset(block, 0xa5, SSV6K_FW_BLOCK_SIZE);
		memcpy(block, fw->data + offset, chunk);

		ret = ssv6k_sdio_write_sram(dev, sram_ptr, block,
					    SSV6K_FW_BLOCK_SIZE);
		if (ret)
			goto out_reset;

		for (i = 0; i < SSV6K_FW_BLOCK_SIZE / sizeof(u32); i++)
			checksum += ssv6k_get_le32(block + i * sizeof(u32));

		offset += chunk;
		sram_ptr += SSV6K_FW_BLOCK_SIZE;
		block_count++;
	}

	checksum = ((checksum >> 24) + (checksum >> 16) +
		    (checksum >> 8) + checksum) & 0xff;
	checksum <<= 16;

	ret = ssv6k_sdio_write_reg(dev, ADR_TX_SEG, block_count << 16);
	if (ret)
		goto out_reset;
	ret = ssv6k_sdio_write_reg(dev, ADR_BRG_SW_RST, 1);
	if (ret)
		goto out_reset;
	msleep(50);

	ret = ssv6k_sdio_read_reg(dev, ADR_TX_SEG, &status);
	if (ret)
		goto out_reset;
	if ((status & SSV6K_FW_STATUS_MASK) != checksum) {
		dev_err(dev->dev, "firmware checksum mismatch: got %#x expected %#x\n",
			status & SSV6K_FW_STATUS_MASK, checksum);
		ret = -EILSEQ;
		goto out_reset;
	}

	ret = ssv6k_sdio_write_reg(dev, ADR_TX_SEG,
				   (~checksum) & SSV6K_FW_STATUS_MASK);
	if (ret)
		goto out_reset;
	dev->firmware_loaded = true;

out_free:
	kfree(block);
	return ret;

out_reset:
	/* Best-effort reset after an upload error. */
	reset_ret = ssv6k_sdio_write_reg(dev, ADR_BRG_SW_RST, 1);
	if (reset_ret) {
		dev_err(dev->dev, "failed to reset after firmware error: %d\n",
			reset_ret);
		if (!ret)
			ret = reset_ret;
	}
	goto out_free;
}

/* Request the runtime firmware blob; it is not bundled with this module. */
int ssv6k_sdio_load_firmware(struct ssv6k_dev *dev, const char *name)
{
	const struct firmware *fw;
	int ret;

	ret = request_firmware(&fw, name, dev->dev);
	if (ret) {
		dev_err(dev->dev, "cannot request firmware %s: %d\n", name, ret);
		return ret;
	}
	if (!fw->size) {
		ret = -EINVAL;
		goto out_release;
	}

	ret = ssv6k_sdio_upload_firmware(dev, fw);
out_release:
	release_firmware(fw);
	return ret;
}

/* Called with the SDIO host claimed.  It drops the host while sleeping so
 * an active ISR can finish and reclaim it before removal continues.
 */
static void ssv6k_sdio_wait_irq_locked(struct ssv6k_dev *dev)
{
	while (atomic_read(&dev->irq_handling)) {
		sdio_release_host(dev->func);
		wait_event(dev->irq_wait_q,
			   atomic_read(&dev->irq_handling) == 0);
		sdio_claim_host(dev->func);
	}
}

/* The SDIO ISR only schedules RX work; packet processing happens later. */
static void ssv6k_sdio_irq_handler(struct sdio_func *func)
{
	struct ssv6k_dev *dev = sdio_get_drvdata(func);

	if (!dev) {
		sdio_release_host(func);
		sdio_claim_host(func);
		return;
	}

	atomic_inc(&dev->irq_handling);
	/* The SDIO handler runs with the host claimed, including on the
	 * disabled path, so always balance the claim before returning.
	 */
	sdio_release_host(func);
	if (dev->rx_enabled)
		ssv6k_rx_schedule(dev);
	sdio_claim_host(func);
	if (atomic_dec_and_test(&dev->irq_handling))
		wake_up(&dev->irq_wait_q);
}

/* Enable RX interrupts and install the handler, cleaning up on failure. */
int ssv6k_sdio_irq_enable(struct ssv6k_dev *dev)
{
	bool claimed = false;
	int mask_ret = 0;
	int ret = 0;

	if (dev->irq_enabled) {
		if (dev->rx_enabled)
			return 0;
		/* A previous release failed; reuse the registered handler. */
		dev->rx_enabled = true;
		sdio_claim_host(dev->func);
		sdio_writeb(dev->func, SSV6K_SDIO_INT_MASK_ENABLE,
			    REG_INT_MASK, &ret);
		if (!ret)
			sdio_writeb(dev->func, SSV6K_SDIO_INT_TRIGGER,
				    REG_INT_TRIGGER, &ret);
		sdio_release_host(dev->func);
		if (ret)
			dev->rx_enabled = false;
		return ret;
	}

	dev->rx_enabled = true;
	sdio_claim_host(dev->func);
	sdio_writeb(dev->func, SSV6K_SDIO_INT_MASK_ENABLE, REG_INT_MASK,
		    &ret);
	if (!ret) {
		ret = sdio_claim_irq(dev->func, ssv6k_sdio_irq_handler);
		if (!ret)
			claimed = true;
	}
	if (!ret)
		sdio_writeb(dev->func, SSV6K_SDIO_INT_TRIGGER,
			    REG_INT_TRIGGER, &ret);
	sdio_release_host(dev->func);
	if (!ret) {
		dev->irq_enabled = true;
		return 0;
	}

	/* Do not leave an unmasked interrupt without a usable handler. */
	sdio_claim_host(dev->func);
	ssv6k_sdio_wait_irq_locked(dev);
	sdio_writeb(dev->func, SSV6K_SDIO_INT_MASK_ALL, REG_INT_MASK,
		    &mask_ret);
	if (claimed && !mask_ret) {
		int release_ret = sdio_release_irq(dev->func);

		if (release_ret) {
			dev_err(dev->dev, "failed to clean up SDIO IRQ: %d\n",
				release_ret);
			dev->irq_enabled = true;
		}
	} else if (claimed) {
		/* Keep the handler so a later enable can retry safely. */
		dev->irq_enabled = true;
	}
	sdio_release_host(dev->func);
	if (mask_ret)
		dev_err(dev->dev, "failed to restore SDIO interrupt mask: %d\n",
			mask_ret);
	dev->rx_enabled = false;
	return ret;
}

/* Mask interrupts and wait for active ISR handling before releasing it. */
void ssv6k_sdio_irq_disable(struct ssv6k_dev *dev)
{
	int mask_ret = 0;
	int ret;

	dev->rx_enabled = false;
	sdio_claim_host(dev->func);
	ssv6k_sdio_wait_irq_locked(dev);
	if (!dev->irq_enabled) {
		sdio_release_host(dev->func);
		return;
	}

	sdio_writeb(dev->func, SSV6K_SDIO_INT_MASK_ALL, REG_INT_MASK,
		    &mask_ret);
	if (mask_ret) {
		/* Keep the handler registered so removal cannot free it. */
		dev_err(dev->dev, "failed to mask SDIO interrupts: %d\n",
			mask_ret);
		sdio_release_host(dev->func);
		return;
	}
	ret = sdio_release_irq(dev->func);
	sdio_release_host(dev->func);
	if (ret) {
		/* Keep irq_enabled set: the handler may still be registered. */
		dev_err(dev->dev, "failed to release SDIO IRQ: %d\n", ret);
		return;
	}
	dev->irq_enabled = false;
}

int ssv6k_hw_init(struct ssv6k_dev *dev)
{
	struct sdio_func *func = dev->func;
	u32 data = 0;
	u32 reg = 0;
	int ret = 0;
	int i;

	sdio_claim_host(func);
	for (i = 0; i < 3; i++) {
		data |= (u32)sdio_readb(func, REG_DATA_IO_PORT_0 + i, &ret) <<
			(8 * i);
		if (ret)
			goto out;
		reg |= (u32)sdio_readb(func, REG_REG_IO_PORT_0 + i, &ret) <<
		       (8 * i);
		if (ret)
			goto out;
	}

	ret = sdio_set_block_size(func, SSV6K_SDIO_BLOCK_SIZE);
	if (ret)
		goto out;
	sdio_writeb(func, 0, REG_Fn1_STATUS, &ret);
	if (ret)
		goto out;

	dev->ioport_data = data;
	dev->ioport_reg = reg;
out:
	sdio_release_host(func);
	return ret;
}

/* Allocate mac80211 state, enable SDIO function 1, and discover I/O ports. */
static int ssv6k_sdio_probe(struct sdio_func *func,
			    const struct sdio_device_id *id)
{
	struct ieee80211_hw *hw;
	struct ssv6k_dev *dev;
	int ret;

	(void)id;
	if (func->num != 1)
		return -ENODEV;

	hw = ieee80211_alloc_hw(sizeof(*dev), &ssv6k_mac_ops);
	if (!hw)
		return -ENOMEM;
	dev = hw->priv;
	memset(dev, 0, sizeof(*dev));
	dev->hw = hw;
	dev->func = func;
	dev->dev = &func->dev;
	SET_IEEE80211_DEV(hw, dev->dev);
	mutex_init(&dev->lock);
	INIT_WORK(&dev->rx_work, ssv6k_rx_work);
	init_waitqueue_head(&dev->fw_wait_q);
	init_waitqueue_head(&dev->start_wait_q);
	init_waitqueue_head(&dev->irq_wait_q);
	atomic_set(&dev->irq_handling, 0);
	spin_lock_init(&dev->iq_lock);
	dev->iq_cali_done = SSV6K_IQ_CALI_FAILED;
	sdio_set_drvdata(func, dev);

	sdio_claim_host(func);
	ret = sdio_enable_func(func);
	sdio_release_host(func);
	if (ret)
		goto err_free_hw;
	msleep(10);

	ret = ssv6k_hw_init(dev);
	if (ret)
		goto err_disable_func;
	ret = ssv6k_mac_register(dev);
	if (ret)
		goto err_disable_func;
	return 0;

err_disable_func:
	sdio_claim_host(func);
	sdio_disable_func(func);
	sdio_release_host(func);
err_free_hw:
	sdio_set_drvdata(func, NULL);
	ieee80211_free_hw(hw);
	return ret;
}

/*
 * Stop hardware before freeing mac80211 state. If cleanup cannot be completed
 * safely, leave the device registered rather than freeing live state.
 */
static void ssv6k_sdio_remove(struct sdio_func *func)
{
	struct ssv6k_dev *dev = sdio_get_drvdata(func);

	if (!dev)
		return;

	ssv6k_hw_stop(dev);
	if (dev->irq_enabled || dev->firmware_loaded ||
	    dev->rf_override_active) {
		dev_err(dev->dev,
			"hardware cleanup incomplete; leaving SSV device registered\n");
		return;
	}
	cancel_work_sync(&dev->rx_work);
	ssv6k_mac_unregister(dev);

	sdio_claim_host(func);
	sdio_disable_func(func);
	sdio_release_host(func);
	sdio_set_drvdata(func, NULL);
	ieee80211_free_hw(dev->hw);
}

static struct sdio_driver ssv6k_sdio_driver = {
	.name = "ssv6k",
	.id_table = ssv6k_sdio_ids,
	.probe = ssv6k_sdio_probe,
	.remove = ssv6k_sdio_remove,
};

int ssv6k_sdio_register(void)
{
	return sdio_register_driver(&ssv6k_sdio_driver);
}

void ssv6k_sdio_unregister(void)
{
	sdio_unregister_driver(&ssv6k_sdio_driver);
}
