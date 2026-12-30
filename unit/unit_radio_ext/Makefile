# -*- Mode: makefile-gmake -*-

EXE = unit_radio_ext
PLUGIN_SRC = mtk_radio_ext.c mtk_radio_ext_hidl.c mtk_radio_ext_aidl.c \
  mtk_util.c
COMMON_SRC =

include ../common/Makefile

# The rest of libgbinder is the real one, though nothing here transacts
LIBS += $(shell pkg-config --libs libgbinder-radio libgbinder)
