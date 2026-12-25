/*
 * Hardware interface copyright (c) 2015 South Silicon Valley Microelectronics Inc.
 * Hardware interface copyright (c) 2015 iComm Corporation
 * Fresh rewrite: SSV6K contributors.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/jiffies.h>
#include <linux/module.h>

#include "ssv6k.h"
#include "ssv6k_rf_tables.h"

/* RF control and EFUSE registers used by the experimental setup. */
#define SSV6K_RF_CONTROL_REG 0xce010000
#define SSV6K_RF_CONTROL_MASK 0x00003000
#define SSV6K_RF_DISABLE_VALUE 0x00001000
#define SSV6K_RF_ENABLE_VALUE 0x00002000

#define SSV6K_EFUSE_CONTROL_REG 0xc0000328
#define SSV6K_EFUSE_ID_SWITCH 0xc2000128
#define SSV6K_EFUSE_ID_DATA 0xc200014c
#define SSV6K_EFUSE_READ_SWITCH 0xc200012c
#define SSV6K_EFUSE_RAW_DATA 0xc2000150

#define SSV6K_RF_LOCK_RETRIES 20
#define SSV6K_RF_TUNE_ATTEMPTS 100

/* Match the supplied configuration by default: 1 = LDO, 0 = DCDC. */
static int ssv6k_regulator = 1;
module_param(ssv6k_regulator, int, 0444);
MODULE_PARM_DESC(ssv6k_regulator, "RF regulator: 0=DCDC, 1=LDO (default)");

/* 0 keeps the chip/default gain; 1-14 select wifi_tx_gain entries. */
static int ssv6k_gain_level_b;
module_param(ssv6k_gain_level_b, int, 0444);
MODULE_PARM_DESC(ssv6k_gain_level_b, "11b TX gain level: 0=default, 1-14=table index");
static int ssv6k_gain_level_gn;
module_param(ssv6k_gain_level_gn, int, 0444);
MODULE_PARM_DESC(ssv6k_gain_level_gn, "11g/n TX gain level: 0=default, 1-14=table index");

struct ssv6k_rf_channel {
	u8 channel;
	u32 n;
	u32 f;
	u16 precision;
};

/* 24 MHz crystal table from the supplied hardware reference. */
static const struct ssv6k_rf_channel ssv6k_rf_24mhz[] = {
	{ .channel = 1,  .n = 0x000000c9, .f = 0x000000, .precision = 3859 },
	{ .channel = 2,  .n = 0x000000c9, .f = 0x6aaaab, .precision = 3867 },
	{ .channel = 3,  .n = 0x000000c9, .f = 0xd55555, .precision = 3875 },
	{ .channel = 4,  .n = 0x000000ca, .f = 0x400000, .precision = 3883 },
	{ .channel = 5,  .n = 0x000000ca, .f = 0xaaaaab, .precision = 3891 },
	{ .channel = 6,  .n = 0x000000cb, .f = 0x155555, .precision = 3899 },
	{ .channel = 7,  .n = 0x000000cb, .f = 0x800000, .precision = 3907 },
	{ .channel = 8,  .n = 0x000000cb, .f = 0xeaaaab, .precision = 3915 },
	{ .channel = 9,  .n = 0x000000cc, .f = 0x555555, .precision = 3923 },
	{ .channel = 10, .n = 0x000000cc, .f = 0xc00000, .precision = 3931 },
	{ .channel = 11, .n = 0x000000cd, .f = 0x2aaaab, .precision = 3939 },
	{ .channel = 12, .n = 0x000000cd, .f = 0x955555, .precision = 3947 },
	{ .channel = 13, .n = 0x000000ce, .f = 0x000000, .precision = 3955 },
	{ .channel = 14, .n = 0x000000cf, .f = 0x000000, .precision = 3974 },
};

struct ssv6k_rf_override {
	u32 address;
	u32 value;
};

static const struct ssv6k_rf_override ssv6k_z_ch13_14[] = {
	{ ADR_ABB_REGISTER_1, 0x151559fc },
	{ ADR_LDO_REGISTER, 0x00eb7c1c },
	{ ADR_RX_ADC_REGISTER, 0x20d000d2 },
};

static const struct ssv6k_rf_override ssv6k_p_ch13_14[] = {
	{ ADR_ABB_REGISTER_1, 0x151559fc },
	{ ADR_RX_ADC_REGISTER, 0x20d000d2 },
};

struct ssv6k_rf_chip_override {
	u32 address;
	u32 q_value;
	u32 z_value;
	u32 p_value;
};

static const struct ssv6k_rf_chip_override ssv6k_chip_overrides[] = {
	{ 0xce010008, 0x008df61b, 0x004d561c, 0x008b7c1c },
	{ 0xce010014, 0x3d3e84fe, 0x3d9e84fe, 0x3d7e84fe },
	{ 0xce010018, 0x01457d79, 0x00457d79, 0x01457d79 },
	{ 0xce01001c, 0x000103a7, 0x000103eb, 0x000103eb },
	{ 0xce010020, 0x000103a6, 0x000103ea, 0x000103ea },
	{ 0xce01002c, 0x00032ca8, 0x00062ca8, 0x00032ca8 },
	{ 0xce010048, 0xfccccf27, 0xfccccf27, 0xfccccc27 },
	{ 0xce010050, 0x0047c000, 0x0047c000, 0x0047c000 },
	{ ADR_TX_GAIN_FACTOR, 0x5b606c72, 0x60606060, 0x6c726c72 },
};

/* Read-modify-write helper for hardware registers. */
static int ssv6k_rf_update_bits(struct ssv6k_dev *dev, u32 address,
				u32 mask, u32 value)
{
	u32 reg;
	int ret;

	ret = ssv6k_sdio_read_reg(dev, address, &reg);
	if (ret)
		return ret;
	reg = (reg & ~mask) | (value & mask);
	return ssv6k_sdio_write_reg(dev, address, reg);
}

static int ssv6k_rf_enable(struct ssv6k_dev *dev)
{
	return ssv6k_rf_update_bits(dev, SSV6K_RF_CONTROL_REG,
				    SSV6K_RF_CONTROL_MASK,
				    SSV6K_RF_ENABLE_VALUE);
}

int ssv6k_rf_disable(struct ssv6k_dev *dev)
{
	return ssv6k_rf_update_bits(dev, SSV6K_RF_CONTROL_REG,
				    SSV6K_RF_CONTROL_MASK,
				    SSV6K_RF_DISABLE_VALUE);
}

static const struct ssv6k_rf_override *ssv6k_ch_overrides(
	struct ssv6k_dev *dev, size_t *count)
{
	if (!dev->chip_identity_valid)
		return NULL;

	if (dev->chip_identity == SSV6051Z) {
		*count = ARRAY_SIZE(ssv6k_z_ch13_14);
		return ssv6k_z_ch13_14;
	}
	if (dev->chip_identity == SSV6051P) {
		*count = ARRAY_SIZE(ssv6k_p_ch13_14);
		return ssv6k_p_ch13_14;
	}
	return NULL;
}

static int ssv6k_rf_restore_override(struct ssv6k_dev *dev,
				     const struct ssv6k_rf_override *overrides,
				     size_t count)
{
	size_t i;
	int ret = 0;
	int err;

	for (i = 0; i < count; i++) {
		err = ssv6k_sdio_write_reg(dev, overrides[i].address,
					   dev->rf_saved_regs[i]);
		if (err && !ret)
			ret = err;
	}
	if (ret)
		return ret;
	dev->rf_override_active = false;
	dev->rf_saved_count = 0;
	return 0;
}

/*
 * Channels 13 and 14 need chip-specific register overrides. Save the original
 * values so they can be restored when leaving those channels.
 */
static int ssv6k_rf_apply_ch_override(struct ssv6k_dev *dev, bool high)
{
	const struct ssv6k_rf_override *overrides;
	size_t count = 0;
	size_t i;
	int ret;

	overrides = ssv6k_ch_overrides(dev, &count);
	if (!overrides)
		return 0;

	if (high) {
		if (count > SSV6K_RF_MAX_SAVED_REGS)
			return -EINVAL;
		if (dev->rf_override_active && !dev->rf_saved_count)
			return -EIO;

		if (!dev->rf_override_active) {
			for (i = 0; i < count; i++) {
				ret = ssv6k_sdio_read_reg(dev,
						overrides[i].address,
						&dev->rf_saved_regs[i]);
				if (ret)
					return ret;
			}
			dev->rf_saved_count = count;
			dev->rf_override_active = true;
		}

		/* Reapply even when already active: a previous rollback may
		 * have failed after only part of the register set was restored.
		 */
		for (i = 0; i < count; i++) {
			ret = ssv6k_sdio_write_reg(dev, overrides[i].address,
						   overrides[i].value);
			if (ret) {
				int rollback_ret = ssv6k_rf_restore_override(dev, overrides,
							     count);

				if (rollback_ret)
					dev_err(dev->dev, "RF override rollback failed: %d\n",
						rollback_ret);
				return ret;
			}
		}
		return 0;
	}

	if (!dev->rf_override_active)
		return 0;
	return ssv6k_rf_restore_override(dev, overrides,
					 dev->rf_saved_count);
}

int ssv6k_rf_restore(struct ssv6k_dev *dev)
{
	if (!dev->rf_override_active)
		return 0;
	return ssv6k_rf_apply_ch_override(dev, false);
}

/* Program one 24 MHz channel and poll until the PLL reports lock. */
static int ssv6k_rf_tune_once(struct ssv6k_dev *dev,
			      const struct ssv6k_rf_channel *channel)
{
	u32 reg;
	int retry;
	int ret;

	ret = ssv6k_rf_disable(dev);
	if (ret)
		return ret;

	/* The selected 24 MHz crystal uses a cleared SDM edge-select bit. */
	ret = ssv6k_rf_update_bits(dev, ADR_SYN_DIV_SDM_XOSC, BIT(13), 0);
	if (ret)
		return ret;
	ret = ssv6k_rf_update_bits(dev, ADR_SX_LCK_BIN_REGISTERS_I,
				   BIT(19), BIT(19));
	if (ret)
		return ret;
	ret = ssv6k_rf_update_bits(dev, ADR_SYN_REGISTER_1,
				   0x00ffffff, channel->f);
	if (ret)
		return ret;
	ret = ssv6k_rf_update_bits(dev, ADR_SYN_REGISTER_2,
				   0x000007ff, channel->n);
	if (ret)
		return ret;

	/* The reference reads this register before programming precision. */
	ret = ssv6k_sdio_read_reg(dev, ADR_SX_LCK_BIN_REGISTERS_I, &reg);
	if (ret)
		return ret;
	ret = ssv6k_rf_update_bits(dev, ADR_SX_LCK_BIN_REGISTERS_II,
				   0x1fff, channel->precision);
	if (ret)
		return ret;
	ret = ssv6k_rf_update_bits(dev, ADR_MANUAL_ENABLE_REGISTER,
				   BIT(14), 0);
	if (ret)
		return ret;
	ret = ssv6k_rf_update_bits(dev, ADR_MANUAL_ENABLE_REGISTER,
				   BIT(14), BIT(14));
	if (ret)
		return ret;

	for (retry = 0; retry < SSV6K_RF_LOCK_RETRIES; retry++) {
		if (READ_ONCE(dev->stop_requested))
			return -ECANCELED;
		mdelay(1);
		ret = ssv6k_sdio_read_reg(dev, ADR_READ_ONLY_FLAGS_1, &reg);
		if (ret)
			return ret;
		if (reg & 0x2) {
			ret = ssv6k_sdio_read_reg(dev, ADR_READ_ONLY_FLAGS_2,
						  &reg);
			if (ret)
				return ret;
			return ssv6k_rf_enable(dev);
		}
	}
	return -ETIMEDOUT;
}

/* Apply crystal, regulator, and chip-specific values while writing tables. */
static u32 ssv6k_rf_value_base(struct ssv6k_dev *dev, u32 address, u32 base)
{
	u32 value = base;
	size_t i;

	/* Overrides for the selected 24 MHz crystal. */
	switch (address) {
	case ADR_SX_ENABLE_REGISTER:
		value = 0x0003e07c;
		break;
	case ADR_DPLL_DIVIDER_REGISTER:
		value = 0x00406000;
		break;
	case ADR_DPLL_FB_DIVIDER_REGISTERS_I:
		value = 0x00000028;
		break;
	case ADR_DPLL_FB_DIVIDER_REGISTERS_II:
		value = 0x00000000;
		break;
	case ADR_PMU_2:
		value &= ~1U;
		if (ssv6k_regulator != 1)
			value |= 1;
		break;
	default:
		break;
	}

	if (!dev->chip_identity_valid)
		return value;

	for (i = 0; i < ARRAY_SIZE(ssv6k_chip_overrides); i++) {
		const struct ssv6k_rf_chip_override *override =
			&ssv6k_chip_overrides[i];

		if (override->address != address)
			continue;
		if (dev->chip_identity == SSV6051Z)
			return override->z_value;
		if (dev->chip_identity == SSV6051P)
			return override->p_value;
		if (dev->chip_identity == SSV6051Q_P1 ||
		    dev->chip_identity == SSV6051Q_P2 ||
		    dev->chip_identity == SSV6051Q)
			return override->q_value;
		return value;
	}
	return value;
}

static bool ssv6k_gain_level_valid(int level)
{
	return level >= 0 && level < (int)ARRAY_SIZE(wifi_tx_gain);
}

static int ssv6k_rf_check_gain_levels(struct ssv6k_dev *dev)
{
	if (!ssv6k_gain_level_valid(ssv6k_gain_level_b) ||
	    !ssv6k_gain_level_valid(ssv6k_gain_level_gn)) {
		dev_err(dev->dev,
			"invalid TX gain levels B=%d GN=%d (valid 0..%d)\n",
			ssv6k_gain_level_b, ssv6k_gain_level_gn,
			(int)ARRAY_SIZE(wifi_tx_gain) - 1);
		return -EINVAL;
	}
	return 0;
}

/* Apply the reference's independent B (low word) and GN (high word) overrides. */
static u32 ssv6k_rf_value(struct ssv6k_dev *dev, u32 address, u32 base)
{
	u32 value = ssv6k_rf_value_base(dev, address, base);

	if (address != ADR_TX_GAIN_FACTOR)
		return value;
	if (ssv6k_gain_level_b) {
		value &= 0xffff0000;
		value |= wifi_tx_gain[ssv6k_gain_level_b] & 0x0000ffff;
	}
	if (ssv6k_gain_level_gn) {
		value &= 0x0000ffff;
		value |= wifi_tx_gain[ssv6k_gain_level_gn] & 0xffff0000;
	}
	return value;
}

static int ssv6k_rf_write_table(struct ssv6k_dev *dev,
				const ssv_cabrio_reg *table, size_t count,
				const char *name)
{
	size_t i;
	int ret;

	for (i = 0; i < count; i++) {
		u32 value = ssv6k_rf_value(dev, table[i].address,
					   table[i].data);

		ret = ssv6k_sdio_write_reg(dev, table[i].address, value);
		if (ret) {
			dev_err(dev->dev, "SSV %s table write failed at %#x: %d\n",
				name, table[i].address, ret);
			return ret;
		}
	}
	return 0;
}

/*
 * Write RF/PHY tables and perform reference-based initialization checks.
 * This sequence is compile-verified but has not been hardware-validated.
 */
int ssv6k_rf_init(struct ssv6k_dev *dev)
{
	u32 reg;
	u32 pll;
	int ret;

	ret = ssv6k_rf_check_gain_levels(dev);
	if (ret)
		return ret;
	if (ssv6k_regulator != 0 && ssv6k_regulator != 1)
		dev_warn(dev->dev, "invalid regulator %d; using DCDC\n",
			 ssv6k_regulator);
	ret = ssv6k_rf_apply_ch_override(dev, false);
	if (ret)
		return ret;
	ret = ssv6k_rf_write_table(dev, asic_rf_setting,
				   ARRAY_SIZE(asic_rf_setting), "RF");
	if (ret)
		return ret;

	ret = ssv6k_sdio_write_reg(dev, ADR_PHY_EN_1, 0);
	if (ret)
		return ret;
	ret = ssv6k_sdio_read_reg(dev, ADR_PHY_EN_0, &reg);
	if (ret)
		return ret;
	if (!(reg & BIT(31))) {
		ret = ssv6k_sdio_read_reg(dev, ADR_DPLL_CP_PFD_REGISTER, &pll);
		if (ret)
			return ret;
		pll |= 0x80000200;
		ret = ssv6k_sdio_write_reg(dev, ADR_DPLL_CP_PFD_REGISTER, pll);
		if (ret)
			return ret;
		pll &= ~0x80000200;
		ret = ssv6k_sdio_write_reg(dev, ADR_DPLL_CP_PFD_REGISTER, pll);
		if (ret)
			return ret;
		mdelay(10);
	}

	ret = ssv6k_rf_write_table(dev, phy_setting,
				   ARRAY_SIZE(phy_setting), "PHY");
	if (ret)
		return ret;
	ret = ssv6k_sdio_write_reg(dev, ADR_TRX_DUMMY_REGISTER,
				   0xeaaaaaaa);
	if (ret)
		return ret;
	ret = ssv6k_sdio_read_reg(dev, ADR_TRX_DUMMY_REGISTER, &reg);
	if (ret)
		return ret;
	if (reg != 0xeaaaaaaa) {
		dev_err(dev->dev, "SSV RF dummy register verification failed\n");
		return -EIO;
	}

	ret = ssv6k_sdio_write_reg(dev, ADR_PAD53, 0x21);
	if (ret)
		return ret;
	ret = ssv6k_sdio_write_reg(dev, ADR_PAD54, 0x3000);
	if (ret)
		return ret;
	ret = ssv6k_sdio_write_reg(dev, ADR_PIN_SEL_0, 0x4000);
	if (ret)
		return ret;
	ret = ssv6k_sdio_write_reg(dev, 0xc0000304, 1);
	if (ret)
		return ret;
	ret = ssv6k_sdio_write_reg(dev, 0xc0000308, 1);
	if (ret)
		return ret;
	ret = ssv6k_sdio_write_reg(dev, ADR_CLOCK_SELECTION, 3);
	if (ret)
		return ret;
	return ssv6k_sdio_write_reg(dev, ADR_TRX_DUMMY_REGISTER,
				    0xaaaaaaaa);
}

/* Publish IQ state to both the calibration waiter and interrupt handler. */
void ssv6k_iq_set_state(struct ssv6k_dev *dev, u32 state)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->iq_lock, flags);
	dev->iq_cali_done = state;
	spin_unlock_irqrestore(&dev->iq_lock, flags);
	wake_up_interruptible(&dev->fw_wait_q);
}

/*
 * Quiesce RX and discard queued packets before arming a calibration. This
 * reduces stale-event confusion, but the protocol has no generation ID, so
 * it cannot provide a complete late-event guarantee.
 */
static int ssv6k_iq_drain_rx(struct ssv6k_dev *dev)
{
	unsigned int count;
	int ret = 0;
	int err;

	if (READ_ONCE(dev->stop_requested))
		return -ECANCELED;
	ssv6k_iq_set_state(dev, SSV6K_IQ_CALI_FAILED);
	err = ssv6k_sdio_irq_disable(dev);
	if (err)
		ret = err;
	cancel_work_sync(&dev->rx_work);

	for (count = 0; count < 64; count++) {
		struct sk_buff *skb;

		err = ssv6k_sdio_read_packet(dev, &skb);
		if (err == -ENODATA)
			break;
		if (err) {
			if (!ret)
				ret = err;
			break;
		}
		dev_kfree_skb_any(skb);
	}
	if (count == 64 && !ret)
		ret = -EAGAIN;

	if (READ_ONCE(dev->stop_requested)) {
		if (!ret)
			ret = -ECANCELED;
		return ret;
	}
	err = ssv6k_sdio_irq_enable(dev);
	if (err && !ret)
		ret = err;
	return ret;
}

/*
 * Build and send the IQ calibration command, then wait for its host event.
 * The supplied event format has no generation ID, so late events remain a
 * hardware-validation risk.
 */
int ssv6k_rf_iq_calibrate(struct ssv6k_dev *dev)
{
	struct ssv6xxx_iqk_cfg cfg = { 0 };
	struct cfg_host_cmd *cmd;
	u8 *payload;
	ssv_cabrio_reg *phy_dst;
	ssv_cabrio_reg *rf_dst;
	struct sk_buff *skb;
	size_t total = HOST_CMD_HDR_LEN + IQK_CFG_LEN +
		       PHY_SETTING_SIZE + RF_SETTING_SIZE;
	u32 gain = 0x565b565b;
	size_t i;
	long wait_ret;
	int ret;

	if (PHY_SETTING_SIZE > MAX_PHY_SETTING_TABLE_SIZE ||
	    RF_SETTING_SIZE > MAX_RF_SETTING_TABLE_SIZE)
		return -EINVAL;

	ret = ssv6k_rf_check_gain_levels(dev);
	if (ret)
		return ret;
	ret = ssv6k_iq_drain_rx(dev);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(phy_setting); i++) {
		if (phy_setting[i].address == ADR_TX_GAIN_FACTOR) {
			gain = ssv6k_rf_value(dev, phy_setting[i].address,
					      phy_setting[i].data);
			break;
		}
	}

	cfg.cfg_xtal = SSV6XXX_IQK_CFG_XTAL_24M;
	cfg.cfg_pa = SSV6XXX_IQK_CFG_PA_DEF;
	cfg.cfg_tssi_trgt = 26;
	cfg.cfg_tssi_div = 3;
	cfg.cmd_sel = SSV6XXX_IQK_CMD_INIT_CALI;
	cfg.fx_sel = SSV6XXX_IQK_TEMPERATURE | SSV6XXX_IQK_RXDC |
		     SSV6XXX_IQK_RXRC | SSV6XXX_IQK_TXDC |
		     SSV6XXX_IQK_TXIQ | SSV6XXX_IQK_RXIQ;
	cfg.cfg_def_tx_scale_11b = gain & 0xff;
	cfg.cfg_def_tx_scale_11b_p0d5 = (gain >> 8) & 0xff;
	cfg.cfg_def_tx_scale_11g = (gain >> 16) & 0xff;
	cfg.cfg_def_tx_scale_11g_p0d5 = (gain >> 24) & 0xff;
	cfg.phy_tbl_size = PHY_SETTING_SIZE;
	cfg.rf_tbl_size = RF_SETTING_SIZE;

	skb = alloc_skb(total, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;
	skb_put(skb, total);
	memset(skb->data, 0, total);
	cmd = (struct cfg_host_cmd *)skb->data;
	cmd->len = total;
	cmd->c_type = HOST_CMD;
	cmd->h_cmd = SSV6XXX_HOST_CMD_INIT_CALI;
	payload = skb->data + HOST_CMD_HDR_LEN;
	memcpy(payload, &cfg, IQK_CFG_LEN);

	phy_dst = (ssv_cabrio_reg *)(payload + IQK_CFG_LEN);
	for (i = 0; i < ARRAY_SIZE(phy_setting); i++) {
		phy_dst[i].address = phy_setting[i].address;
		phy_dst[i].data = ssv6k_rf_value(dev, phy_setting[i].address,
						 phy_setting[i].data);
	}
	rf_dst = (ssv_cabrio_reg *)(payload + IQK_CFG_LEN +
				     PHY_SETTING_SIZE);
	for (i = 0; i < ARRAY_SIZE(asic_rf_setting); i++) {
		rf_dst[i].address = asic_rf_setting[i].address;
		rf_dst[i].data = ssv6k_rf_value(dev, asic_rf_setting[i].address,
						asic_rf_setting[i].data);
	}

	if (READ_ONCE(dev->stop_requested)) {
		dev_kfree_skb_any(skb);
		return -ECANCELED;
	}
	ssv6k_iq_set_state(dev, SSV6K_IQ_CALI_RUNNING);
	ret = ssv6k_sdio_write_packet(dev, skb, 0);
	dev_kfree_skb_any(skb);
	if (ret) {
		ssv6k_iq_set_state(dev, SSV6K_IQ_CALI_FAILED);
		return ret;
	}

	wait_ret = wait_event_interruptible_timeout(dev->fw_wait_q,
		READ_ONCE(dev->iq_cali_done) != SSV6K_IQ_CALI_RUNNING ||
		READ_ONCE(dev->stop_requested), msecs_to_jiffies(500));
	if (READ_ONCE(dev->stop_requested)) {
		ssv6k_iq_set_state(dev, SSV6K_IQ_CALI_FAILED);
		return -ECANCELED;
	}
	if (!wait_ret) {
		int drain_ret = ssv6k_iq_drain_rx(dev);

		if (drain_ret)
			return drain_ret;
		return -ETIME;
	}
	if (wait_ret < 0) {
		ssv6k_iq_set_state(dev, SSV6K_IQ_CALI_FAILED);
		return wait_ret;
	}
	if (READ_ONCE(dev->iq_cali_done) != SSV6K_IQ_CALI_OK)
		return -EIO;
	return 0;
}

/*
 * Select the channel table entry, apply high-channel overrides, and retry
 * tuning while the PLL does not lock.
 */
int ssv6k_rf_set_channel(struct ssv6k_dev *dev, u8 channel)
{
	const struct ssv6k_rf_channel *entry = NULL;
	size_t i;
	int attempt;
	int ret;

	if (channel < 1 || channel > 14)
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(ssv6k_rf_24mhz); i++) {
		if (ssv6k_rf_24mhz[i].channel == channel) {
			entry = &ssv6k_rf_24mhz[i];
			break;
		}
	}
	if (!entry)
		return -EINVAL;

	ret = ssv6k_rf_apply_ch_override(dev, channel >= 13);
	if (ret) {
		dev->channel = 0;
		goto out_restore;
	}

	for (attempt = 0; attempt < SSV6K_RF_TUNE_ATTEMPTS; attempt++) {
		if (READ_ONCE(dev->stop_requested)) {
			ret = -ECANCELED;
			goto out_restore;
		}
		ret = ssv6k_rf_tune_once(dev, entry);
		if (!ret) {
			dev->channel = channel;
			return 0;
		}
		if (ret != -ETIMEDOUT)
			goto out_restore;
	}
	ret = -ETIMEDOUT;

out_restore:
	if (dev->rf_override_active) {
		int rollback_ret = ssv6k_rf_apply_ch_override(dev, false);

		if (rollback_ret)
			dev_err(dev->dev, "RF channel rollback failed: %d\n",
				rollback_ret);
	}
	/* The hardware may have been disabled or only partially restored. */
	dev->channel = 0;
	return ret;
}

/*
 * Read a simplified EFUSE identity. A partial or empty read must not select
 * chip-specific overrides; the generic table is the fallback.
 */
int ssv6k_rf_read_chip_identity(struct ssv6k_dev *dev)
{
	u32 identity = 0;
	u32 raw = 0;
	bool identity_read = false;
	int ret;
	int restore_ret;

	dev->chip_identity_valid = false;
	ret = ssv6k_sdio_write_reg(dev, SSV6K_EFUSE_CONTROL_REG, 0x11);
	if (ret)
		goto out_restore;
	ret = ssv6k_sdio_write_reg(dev, SSV6K_EFUSE_ID_SWITCH, 1);
	if (ret)
		goto out_restore;
	ret = ssv6k_sdio_read_reg(dev, SSV6K_EFUSE_ID_DATA, &identity);
	if (ret)
		goto out_restore;
	identity_read = true;

	ret = ssv6k_sdio_write_reg(dev, SSV6K_EFUSE_READ_SWITCH, 1);
	if (ret)
		goto out_restore;
	ret = ssv6k_sdio_read_reg(dev, SSV6K_EFUSE_RAW_DATA, &raw);
	if (ret)
		goto out_restore;

out_restore:
	restore_ret = ssv6k_sdio_write_reg(dev, SSV6K_EFUSE_CONTROL_REG,
					   0x1800000a);
	if (restore_ret) {
		dev_err(dev->dev, "failed to restore EFUSE control: %d\n",
			restore_ret);
		if (!ret)
			ret = restore_ret;
	}
	if (identity_read && !ret && raw) {
		dev->chip_identity = identity;
		dev->chip_identity_valid = true;
		dev_dbg(dev->dev, "SSV chip identity: %#x (efuse raw %#x)\n",
			identity, raw);
	} else {
		/* Never use chip-specific overrides from a partial or empty
		 * efuse read; the generic table is the safe fallback.
		 */
		dev->chip_identity_valid = false;
		dev_dbg(dev->dev, "incomplete SSV efuse identity read\n");
	}
	if (!ret && (!identity_read || !raw))
		ret = -ENODATA;
	return ret;
}
