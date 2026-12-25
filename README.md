# SSV6K out-of-tree driver

This is a fresh, experimental rewrite of the SSV6051 SDIO wireless driver for
current Linux kernels. It is an out-of-tree module; it does not modify or
install into the kernel running on this machine.

## Sorry, it is Vibe-coded

This is a personal project, so it is Vibe-coded, sorry but, I am not re-writing old vendor unreadable module code from scratch without AI.

## Build

From this directory:

```sh
make -C /path/to/target/kernel/build M=$PWD modules
```

The output is `ssv6k.ko`.

The RF setup currently targets a 24 MHz crystal and defaults to the LDO
regulator from the supplied configuration. To select DCDC instead, load the
module with `ssv6k_regulator=0`.

TX gain levels can be selected with `ssv6k_gain_level_b` and
`ssv6k_gain_level_gn`. Valid indices are 0 through 14; 0 preserves the
chip/default value, while 1 through 14 select entries from the reference
`wifi_tx_gain` table. For example:

```sh
insmod ssv6k.ko ssv6k_gain_level_b=2 ssv6k_gain_level_gn=5
```

The B level replaces the low 16 bits of `ADR_TX_GAIN_FACTOR`, and the GN level
replaces the high 16 bits. Both RF table writes and IQ calibration data use
these values. They are compile-verified only and remain hardware-unverified.

## Firmware

The driver requests `ssv6051-sw.bin` at runtime. Install a legally obtained
copy in the target system's firmware directory, normally
`/lib/firmware/ssv6051-sw.bin`.

No firmware binary or firmware configuration file is included in this
repository. The Armbian firmware repository was checked, but its README
describes proprietary firmware with redistribution restrictions and supplies
no SSV-specific license. See `NOTICE`.

## Implemented and compile-verified

- A new out-of-tree module structure with separate SDIO, hardware, RF,
  mac80211, and packet files.
- SDIO device matching for vendor/device `0x3030:0x3030`, function 1.
- Register and packet transfers with balanced SDIO host claims.
- Runtime firmware request and a newly written upload/checksum path
  (compile-verified only; see the limitations below).
- mac80211 registration with station mode and legacy 2.4 GHz rates.
- Legacy TX/RX descriptor framing with packet-length checks.
- An atomic mac80211 TX callback feeds a bounded process-context worker. The
  worker linearizes nonlinear SKBs, validates 802.11 header lengths and queue
  mappings, assigns sequence numbers, and performs SDIO I/O outside atomic
  context. These paths are compile-verified only.
- RX host-event, descriptor, and 802.11 header validation; aligned RX storage;
  unaligned trailer decoding; and bounded draining of malformed card packets.
  These paths are compile-verified only.
- Reference-based 24 MHz RF/PHY table initialization, IQ calibration command
  and completion handling, channel tuning, and B/GN TX gain-level overrides.
  These paths are compile-verified only and remain hardware-unverified.
- A clean full build against the installed Linux 7.3.9 headers completed with
  zero errors and zero warnings, including `MODPOST` and the final module link.

## Not operational or not verified

- No SSV hardware test has been performed. SDIO probing, firmware upload,
  association, traffic, and removal are not hardware-validated.
- If probe or removal cleanup fails, the driver retains allocated state rather
  than freeing live IRQ/start/SDIO state. There is no deferred retry owner yet;
  after such a failure, do not assume the device can be recovered by unloading
  and reloading the module. A safe deferred-removal design is still required.
- The firmware upload routine uses reference-sized transactions and block-count
  readback, but retains a fatal checksum-mismatch policy instead of the
  reference's success-on-mismatch behavior. It has not been validated with the
  actual firmware and hardware.
- The exact target kernel 7.4 has not been tested; the compile check used the
  installed 7.3.9 headers.
- RF initialization, IQ calibration, and channel tuning are based on the
  supplied reference and target its 24 MHz/LDO configuration by default.
  They have not been hardware-validated; a failure can make start or a
  channel change fail.
- Only station mode and legacy 2.4 GHz rates are exposed. AP mode, HT, VHT,
  aggregation, and hardware encryption are not implemented.
- The TX queue holds at most 64 SKBs. A full or stopped queue frees incoming
  frames rather than providing hardware resource/flow control. Hardware
  TX-done correlation is not implemented, so a successful SDIO write is
  reported with no wireless ACK and does not prove over-the-air delivery.
- Protected frames, RTS/CTS/NAV requests, HT/order frames, and A-MPDU are
  rejected with `-EOPNOTSUPP`; use an open legacy 2.4 GHz network for the
  currently supported subset. RX RSSI calculation remains a simplified
  heuristic rather than the reference's complete calculation.
- IQ completion events have no generation identifier in the supplied format.
  RX draining is implemented before calibration and after timeout, but
  correlation of late events with a later calibration remains unverified.
- Full hardware initialization, power management, and efuse MAC-address
  handling are not complete. If no permanent MAC address is available, the
  driver uses a local randomly generated address.
- The driver is experimental and must not be considered a working replacement
  for the vendor driver until the above items are completed and tested.

## License and attribution

The original South Silicon Valley and iComm copyright notices are retained in
the reused hardware definition headers. See `NOTICE` and `LICENSES/` for the
GPL and ISC license texts and the distinction between those notices. Code and
tables from the unlicensed external reference repository are not included.
Including licenses does not guarantee that a copyright or DMCA claim will not
be made.
