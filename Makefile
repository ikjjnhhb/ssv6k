# SPDX-License-Identifier: GPL-3.0-or-later
#
# Out-of-tree build:
#   make -C /path/to/target/kernel/build M=$PWD modules

obj-m += ssv6k.o
ssv6k-y := \
	src/main.o \
	src/sdio.o \
	src/hw.o \
	src/mac.o \
	src/rf.o \
	src/txrx.o

ccflags-y += -I$(src)/include
