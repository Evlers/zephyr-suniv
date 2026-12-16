# SPDX-License-Identifier: Apache-2.0
# Host tests for the suniv video engine. Requires a C11 compiler and Python 3
# with Pillow. From the workspace root: make -C zephyr-suniv/tests/ve run

CC ?= cc
PYTHON ?= python3
BUILD := $(abspath ../../../build/host-ve)
SRC := ../../drivers/video
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Werror
CPPFLAGS += -I$(BUILD) -I../../include -I$(SRC)

TARGET := $(BUILD)/test_ve_mjpeg
OBJS := $(BUILD)/test_ve_mjpeg.o $(BUILD)/suniv_ve_jpeg_parse.o $(BUILD)/suniv_ve_mjpeg.o
DATA := $(BUILD)/test_data.h

.PHONY: all run clean
.DELETE_ON_ERROR:

all: $(TARGET)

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

run: $(TARGET)
	$(TARGET)

clean:
	$(RM) $(TARGET) $(OBJS) $(OBJS:.o=.d) $(DATA)

-include $(OBJS:.o=.d)
