# -*- Mode: makefile-gmake -*-

EXE = unit_radio_ext
PLUGIN_SRC = mtk_radio_ext.c mtk_aidl.c mtk_util.c
COMMON_SRC = fake_gbinder.c

# Unanswered requests give up after a second instead of a minute
override CFLAGS += -DMTK_RADIO_REQUEST_TIMEOUT_SEC=1

include ../common/Makefile
