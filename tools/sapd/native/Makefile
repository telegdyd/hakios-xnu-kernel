# Cross-build Makefile for native ARM64 sapd (arm64-apple-ios16.5)
.DEFAULT_GOAL := all
.DELETE_ON_ERROR:

THEOS ?= $(HOME)/theos
SDK   ?= $(THEOS)/sdks/iPhoneOS16.5.sdk
LD64  ?= $(THEOS)/toolchain/linux/iphone/bin/ld
LDID  ?= $(shell test -x "$(THEOS)/toolchain/linux/iphone/bin/ldid" && echo "$(THEOS)/toolchain/linux/iphone/bin/ldid" || command -v ldid 2>/dev/null)

CC          = clang
BUILD_DIR   ?= build
TARGET      ?= sapd-ios
ENTITLEMENTS := ../sapd-ent.plist

TARGET_FLAGS  := -target arm64-apple-ios16.5 -isysroot "$(SDK)"
WARN_FLAGS    := -Wall -Wextra -Werror
INC_FLAGS     := -Iinclude
CFLAGS        ?= -O2
OBJCFLAGS     ?= -O2
LDFLAGS       := --ld-path="$(LD64)" -framework Foundation -framework CoreFoundation -framework Security

C_SRCS   := $(wildcard src/*.c)
M_SRCS   := $(wildcard src/*.m)
C_OBJS   := $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(C_SRCS))
M_OBJS   := $(patsubst src/%.m,$(BUILD_DIR)/%.o,$(M_SRCS))
OBJS     := $(C_OBJS) $(M_OBJS)
HEADERS  := $(wildcard include/*.h)

.PHONY: all clean check-toolchain

all: $(TARGET)

check-toolchain:
	@test -n "$(SDK)" && test -d "$(SDK)/System/Library/Frameworks" || \
		{ echo 'Set SDK to the iPhoneOS16.5 SDK directory' >&2; exit 1; }
	@test -x "$(LD64)" || \
		{ echo 'Set LD64 to the cctools linker executable' >&2; exit 1; }
	@test -n "$(LDID)" && test -x "$(LDID)" || \
		{ echo 'Set LDID to the ldid executable' >&2; exit 1; }

$(BUILD_DIR):
	mkdir -p "$@"

$(BUILD_DIR)/%.o: src/%.c $(HEADERS) Makefile | check-toolchain $(BUILD_DIR)
	$(CC) $(TARGET_FLAGS) $(WARN_FLAGS) -std=c11 $(INC_FLAGS) $(CFLAGS) -c "$<" -o "$@"

$(BUILD_DIR)/%.o: src/%.m $(HEADERS) Makefile | check-toolchain $(BUILD_DIR)
	$(CC) $(TARGET_FLAGS) $(WARN_FLAGS) -fobjc-arc $(INC_FLAGS) $(OBJCFLAGS) -c "$<" -o "$@"

$(TARGET): $(OBJS) $(ENTITLEMENTS) | check-toolchain
	$(CC) $(TARGET_FLAGS) $(OBJS) $(LDFLAGS) -o "$@"
	"$(LDID)" -S"$(ENTITLEMENTS)" "$@"

clean:
	rm -rf "$(BUILD_DIR)" "$(TARGET)"
