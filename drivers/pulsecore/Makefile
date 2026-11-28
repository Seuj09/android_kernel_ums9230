# SPDX-License-Identifier: GPL-2.0
# PulseCore build rules

obj-$(CONFIG_PULSECORE)				+= pulsecore.o

pulsecore-y					+= pulsecore_core.o
pulsecore-$(CONFIG_PULSECORE_THERMFLOW)		+= thermflow.o
pulsecore-$(CONFIG_PULSECORE_MEMPULSE)		+= mempulse.o
pulsecore-$(CONFIG_PULSECORE_MEMSCHED)		+= memsched.o
pulsecore-$(CONFIG_PULSECORE_FRAMEPULSE)	+= framepulse.o
pulsecore-$(CONFIG_PULSECORE_IOFLOW)		+= ioflow.o
pulsecore-$(CONFIG_PULSECORE_BINDERPULSE)	+= binderpulse.o
pulsecore-$(CONFIG_PULSECORE_PULSEGUARD)	+= pulseguard.o
