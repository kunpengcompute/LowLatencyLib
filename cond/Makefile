#******************************************************************************
# Copyright (c) 2026 Huawei Technologies Co., Ltd.
# LowLatencyLib is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
# http://license.coscl.org.cn/MulanPSL2
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
# See the Mulan PSL v2 for more details.
#******************************************************************************

CC = gcc

BUILD_TYPE ?= Release

COMMON_CFLAGS = -fPIC -Wall -Wextra -Wno-nonnull-compare -Iinclude \
    -fasynchronous-unwind-tables -funwind-tables -fstack-clash-protection \
    -fexceptions -fno-common -fmerge-all-constants \
    -Wstrict-prototypes -Wold-style-definition -Wwrite-strings -Wundef

COMMON_LDFLAGS = -shared -lpthread -ldl \
    -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack

ifeq ($(BUILD_TYPE), Debug)
    CFLAGS = -O0 -g3 $(COMMON_CFLAGS) -DLOWLAT_COND_DEBUG_ENABLE
    TARGET = liblowlatcond_debug.so
else ifeq ($(BUILD_TYPE), Trace)
    CFLAGS = -O3 -march=native $(COMMON_CFLAGS) -DLOWLAT_COND_USE_TRACE -D_FORTIFY_SOURCE=2
    TARGET = liblowlatcond_trace.so
else ifeq ($(BUILD_TYPE), ASAN)
    CFLAGS = -O0 -g3 $(COMMON_CFLAGS) -fsanitize=address
    TARGET = liblowlatcond_asan.so
else ifeq ($(BUILD_TYPE), UBSAN)
    CFLAGS = -O0 -g3 $(COMMON_CFLAGS) -fsanitize=undefined -fno-sanitize-recover=undefined
    TARGET = liblowlatcond_ubsan.so
else
    CFLAGS = -O3 -march=native $(COMMON_CFLAGS) -D_FORTIFY_SOURCE=2
    TARGET = liblowlatcond.so
endif

LDFLAGS = $(COMMON_LDFLAGS)
ifneq (,$(findstring $(BUILD_TYPE),ASAN UBSAN))
    LDFLAGS += $(CFLAGS)
endif

SRCS = src/lowlat_cond.c src/lowlat_cond_trace.c src/lowlat_cond_whitelist.c
OBJS = $(SRCS:.c=.o)

BUILD_DIR = build_$(BUILD_TYPE)
OBJS_FULL = $(addprefix $(BUILD_DIR)/,$(notdir $(OBJS)))

all: $(TARGET)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(TARGET): $(OBJS_FULL)
	$(CC) $(LDFLAGS) -o $@ $^

$(BUILD_DIR)/%.o: src/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	-rm -rf build_Release build_Debug build_Trace build_ASAN build_UBSAN \
		liblowlatcond.so liblowlatcond_debug.so liblowlatcond_trace.so \
		liblowlatcond_asan.so liblowlatcond_ubsan.so

both: release debug trace asan ubsan

release:
	$(MAKE) BUILD_TYPE=Release

debug:
	$(MAKE) BUILD_TYPE=Debug

trace:
	$(MAKE) BUILD_TYPE=Trace

asan:
	$(MAKE) BUILD_TYPE=ASAN

ubsan:
	$(MAKE) BUILD_TYPE=UBSAN

install: $(TARGET)
	sudo cp $(TARGET) /usr/local/lib/
	sudo install -D -m 644 ../LICENSE /usr/local/share/licenses/liblowlatcond/LICENSE
	sudo ldconfig

.PHONY: all clean install both release debug trace asan ubsan