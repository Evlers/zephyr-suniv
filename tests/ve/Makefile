# SPDX-License-Identifier: Apache-2.0
# Host tests for the suniv video engine. Requires a C11 compiler and Python 3
# with Pillow. From the workspace root: make -C zephyr-suniv/tests/ve run

CC ?= cc
PYTHON ?= python3
BUILD := $(abspath ../../../build/host-ve)
SRC := ../../drivers/video/ve
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Werror
CPPFLAGS += -I$(BUILD) -I../../include -I$(SRC)

TARGET := $(BUILD)/test_ve_mjpeg
OBJS := $(BUILD)/test_ve_mjpeg.o $(BUILD)/suniv_ve_jpeg_parse.o $(BUILD)/suniv_ve_mjpeg.o
AVC_TARGET := $(BUILD)/test_ve_h264
AVC_OBJS := $(BUILD)/test_ve_h264.o $(BUILD)/suniv_ve_h264_parse.o $(BUILD)/suniv_ve_h264_dpb.o
AU_TARGET := $(BUILD)/test_ve_au
AU_OBJS := $(BUILD)/test_ve_au.o $(BUILD)/suniv_ve_au.o
DATA := $(BUILD)/test_data.h

.PHONY: all run clean
.DELETE_ON_ERROR:

all: $(TARGET) $(AVC_TARGET) $(AU_TARGET)

$(BUILD):
	mkdir -p $@

$(DATA): gen_test_data.py | $(BUILD)
	$(PYTHON) $< $@

$(BUILD)/test_ve_mjpeg.o: test_ve_mjpeg.c $(DATA)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/%.o: $(SRC)/%.c | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) $^ -o $@

$(BUILD)/test_ve_h264.o: test_ve_h264.c | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(AVC_TARGET): $(AVC_OBJS)
	$(CC) $(CFLAGS) $^ -o $@

$(BUILD)/test_ve_au.o: test_ve_au.c | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(AU_TARGET): $(AU_OBJS)
	$(CC) $(CFLAGS) $^ -o $@

run: all
	$(TARGET)
	$(AVC_TARGET)
	$(AU_TARGET)

clean:
	$(RM) $(AU_TARGET) $(AU_OBJS) $(AU_OBJS:.o=.d)
	$(RM) $(TARGET) $(OBJS) $(OBJS:.o=.d) $(DATA)
	$(RM) $(AVC_TARGET) $(AVC_OBJS) $(AVC_OBJS:.o=.d)

-include $(AU_OBJS:.o=.d) $(OBJS:.o=.d) $(AVC_OBJS:.o=.d)
