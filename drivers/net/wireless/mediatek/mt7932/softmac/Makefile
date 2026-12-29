# SPDX-License-Identifier: GPL-2.0-only
# The files of the shipped driver once more, for mac80211. An object belongs to one
# module, hence the files here that only include the one above.
obj-$(CONFIG_MT7932_SOFTMAC) += mt7932-softmac.o
ccflags-y += -DMT7932_SOFTMAC
mt7932-softmac-y := mt7932.o recovery.o calibration_transport.o data.o frontend.o link.o startup.o
mt7932-softmac-y += reset.o lifecycle.o station.o power.o wow.o sta.o
