# Makefile for native Linux x86_64 builds of SWBF2 Recompiled (CachyOS / Clang or GCC)
# Keeps all build outputs isolated in ../out/build-linux so the source tree stays tidy.

ifeq ($(origin CC),default)
  CC := clang
endif
AR       ?= ar
OPT      ?= -O3
BUILD_DIR ?= ../out/build-linux
TARGET    := $(BUILD_DIR)/swbf2_recomp
RUNTIME_LIB := $(BUILD_DIR)/libxboxrecomp.a

PKG_CFLAGS := $(shell pkg-config --cflags sdl2 epoxy openssl)
PKG_LIBS   := $(shell pkg-config --libs sdl2 epoxy openssl)

ifeq ($(findstring clang,$(notdir $(CC))),clang)
  LDFLAGS_EXTRA ?= -fuse-ld=lld
endif

COMMON_DEFS := -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_USE_MATH_DEFINES -DBF2_ENABLE_OPENGL=1
INC_DIRS := \
	-Isrc \
	-Isrc/recomp/gen \
	-I../tools/xboxrecomp/include \
	-I../tools/xboxrecomp/include/xbox \
	-I../tools/xboxrecomp/src \
	-I../tools/xboxrecomp/src/platform \
	-I../tools/xboxrecomp/src/kernel \
	-I../tools/xboxrecomp/src/nv2a \
	-I../tools/xboxrecomp/src/apu \
	-I../tools/xboxrecomp/src/audio \
	-I../tools/xboxrecomp/src/usb \
	-I../tools/xboxrecomp/src/input \
	-I../tools/xboxrecomp/src/video

HOST_CFLAGS := -std=gnu11 $(OPT) -fno-strict-aliasing -fwrapv -MMD -MP -pthread -Wall -Wextra -Wno-unused-parameter $(COMMON_DEFS) $(INC_DIRS) $(PKG_CFLAGS)
GEN_CFLAGS  := -std=gnu11 $(OPT) -fno-strict-aliasing -fwrapv -pthread -w $(COMMON_DEFS) $(INC_DIRS)
LDFLAGS     := $(LDFLAGS_EXTRA) -pthread $(PKG_LIBS) -lm -ldl

PLATFORM_SRCS := \
	../tools/xboxrecomp/src/platform/recomp_exit_hook.c \
	../tools/xboxrecomp/src/platform/host_time.c \
	../tools/xboxrecomp/src/platform/win32_compat.c

KERNEL_SRCS := \
	../tools/xboxrecomp/src/kernel/kernel_path.c \
	../tools/xboxrecomp/src/kernel/kernel_pool.c \
	../tools/xboxrecomp/src/kernel/kernel_rtl.c \
	../tools/xboxrecomp/src/kernel/kernel_memory.c \
	../tools/xboxrecomp/src/kernel/kernel_file.c \
	../tools/xboxrecomp/src/kernel/kernel_missing.c \
	../tools/xboxrecomp/src/kernel/kernel_thread.c \
	../tools/xboxrecomp/src/kernel/kernel_sync.c \
	../tools/xboxrecomp/src/kernel/kernel_hal.c \
	../tools/xboxrecomp/src/kernel/kernel_guest_cpu.c \
	../tools/xboxrecomp/src/kernel/kernel_xbox.c \
	../tools/xboxrecomp/src/kernel/kernel_ob.c \
	../tools/xboxrecomp/src/kernel/kernel_io.c \
	../tools/xboxrecomp/src/kernel/kernel_crypto.c \
	../tools/xboxrecomp/src/kernel/kernel_thunks.c \
	../tools/xboxrecomp/src/kernel/kernel_bridge.c \
	../tools/xboxrecomp/src/kernel/xbox_memory_layout.c \
	../tools/xboxrecomp/src/kernel/guest_vmem.c \
	../tools/xboxrecomp/src/kernel/icall_feedback.c \
	../tools/xboxrecomp/src/kernel/recomp_trace.c \
	../tools/xboxrecomp/src/kernel/recomp_diff.c \
	../tools/xboxrecomp/src/kernel/nv2a_pb_scan.c \
	../tools/xboxrecomp/src/kernel/nv2a_pb_exec.c \
	../tools/xboxrecomp/src/kernel/nv2a_flip_hold.c \
	../tools/xboxrecomp/src/kernel/nv2a_vsh_interp.c \
	../tools/xboxrecomp/src/kernel/nv2a_combiner.c

NV2A_SRCS := \
	../tools/xboxrecomp/src/nv2a/nv2a_core.c \
	../tools/xboxrecomp/src/nv2a/nv2a_pgraph_d3d11.c \
	../tools/xboxrecomp/src/nv2a/nv2a_pb_replay.c \
	../tools/xboxrecomp/src/nv2a/nv2a_mmio_hook.c \
	../tools/xboxrecomp/src/nv2a/nv2a_pb_test.c

APU_SRCS := \
	../tools/xboxrecomp/src/apu/apu_core.c \
	../tools/xboxrecomp/src/apu/apu_vp.c \
	../tools/xboxrecomp/src/apu/apu_dsp.c \
	../tools/xboxrecomp/src/apu/apu_mmio_hook.c \
	../tools/xboxrecomp/src/apu/apu_xaudio2.c \
	../tools/xboxrecomp/src/apu/apu_sdl2.c \
	../tools/xboxrecomp/src/apu/apu_wav.c

AUDIO_SRCS := \
	../tools/xboxrecomp/src/audio/dsound_device.c \
	../tools/xboxrecomp/src/audio/wma_decoder.c

USB_SRCS := \
	../tools/xboxrecomp/src/usb/ohci.c \
	../tools/xboxrecomp/src/usb/usb_gamepad.c

INPUT_SRCS := \
	../tools/xboxrecomp/src/input/input_map.c \
	../tools/xboxrecomp/src/input/xinput_device.c \
	../tools/xboxrecomp/src/input/keyboard.c \
	../tools/xboxrecomp/src/input/keyboard_sdl.c \
	../tools/xboxrecomp/src/input/mkb_input.c

VIDEO_SRCS := \
	../tools/xboxrecomp/src/video/video_player.c \
	../tools/xboxrecomp/src/video/video_pump.c \
	../tools/xboxrecomp/src/video/fb_present.c \
	../tools/xboxrecomp/src/video/fb_present_sdl.c

APP_SRCS := \
	src/main.c \
	src/cmdline_parser.c \
	src/recomp_manual.c \
	src/xnet_hle.c \
	src/xnet_hle_guest.c \
	src/overlay_config.c \
	src/overlay_draw.c \
	src/overlay_menu.c \
	src/gpu_world_gl.c \
	src/gpu_shader_jit_gl.c

GEN_SRCS := $(sort $(wildcard src/recomp/gen/recomp_*.c))

RUNTIME_SRCS := $(PLATFORM_SRCS) $(KERNEL_SRCS) $(NV2A_SRCS) $(APU_SRCS) $(AUDIO_SRCS) $(USB_SRCS) $(INPUT_SRCS) $(VIDEO_SRCS)
HOST_SRCS    := $(RUNTIME_SRCS) $(APP_SRCS)

RUNTIME_OBJS := $(patsubst %.c,$(BUILD_DIR)/obj/host/%.o,$(subst ../tools/,tools/,$(RUNTIME_SRCS)))
APP_OBJS     := $(patsubst %.c,$(BUILD_DIR)/obj/host/%.o,$(APP_SRCS))
GEN_OBJS     := $(patsubst %.c,$(BUILD_DIR)/obj/gen/%.o,$(GEN_SRCS))

TEST_BINS := \
	$(BUILD_DIR)/tests/check_cli_args \
	$(BUILD_DIR)/tests/check_xnet_hle \
	$(BUILD_DIR)/tests/check_overlay_config \
	$(BUILD_DIR)/tests/check_overlay_draw \
	$(BUILD_DIR)/tests/check_overlay_widgets \
	$(BUILD_DIR)/tests/xbox_kernel_path \
	$(BUILD_DIR)/tests/xbox_input_map \
	$(BUILD_DIR)/tests/xbox_input_keyboard_sdl \
	$(BUILD_DIR)/tests/xbox_apu_dsp_ack \
	$(BUILD_DIR)/tests/xbox_apu_mixdown \
	$(BUILD_DIR)/tests/xbox_apu_vp \
	$(BUILD_DIR)/tests/xbox_mmx_helpers \
	$(BUILD_DIR)/tests/xbox_xmm_helpers

.PHONY: all tests test clean

all: $(TARGET) tests

tests: $(TEST_BINS)

test: $(TEST_BINS)
	@set -e; \
	for t in $(TEST_BINS); do \
		if [ "$$(basename $$t)" = "xbox_apu_mixdown" ]; then \
			echo "=== Running $$t (mixdown_all=1) ==="; \
			(cd $(BUILD_DIR)/tests && RECOMP_APU_MIXDOWN_ALL=1 RECOMP_TEST_MIXDOWN_EXPECT=1 ./xbox_apu_mixdown); \
			echo "=== Running $$t (mixdown_all=0) ==="; \
			(cd $(BUILD_DIR)/tests && RECOMP_APU_MIXDOWN_ALL=0 RECOMP_TEST_MIXDOWN_EXPECT=0 ./xbox_apu_mixdown); \
		elif [ "$$(basename $$t)" = "xbox_apu_dsp_ack" ]; then \
			echo "=== Running $$t ==="; \
			(cd $(BUILD_DIR)/tests && RECOMP_APU_DSP_ACK=auto ./xbox_apu_dsp_ack); \
		else \
			echo "=== Running $$t ==="; \
			(cd $(BUILD_DIR)/tests && ./$$(basename $$t)); \
		fi; \
	done

$(RUNTIME_LIB): $(RUNTIME_OBJS)
	@mkdir -p $(dir $@)
	$(AR) rcs $@ $^

$(TARGET): $(APP_OBJS) $(GEN_OBJS) $(RUNTIME_LIB)
	@mkdir -p $(dir $@)
	$(CC) $(APP_OBJS) $(GEN_OBJS) $(RUNTIME_LIB) -o $@ $(LDFLAGS)

$(BUILD_DIR)/obj/gen/src/recomp/gen/%.o: src/recomp/gen/%.c
	@mkdir -p $(dir $@)
	$(CC) $(GEN_CFLAGS) -c $< -o $@

$(BUILD_DIR)/obj/host/tools/%.o: ../tools/%.c
	@mkdir -p $(dir $@)
	$(CC) $(HOST_CFLAGS) -c $< -o $@

$(BUILD_DIR)/obj/host/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(HOST_CFLAGS) -c $< -o $@

$(BUILD_DIR)/tests/check_cli_args: tests/check_cli_args.c src/cmdline_parser.c
	@mkdir -p $(dir $@)
	$(CC) -std=c11 $(OPT) -Wall -Wextra -Isrc $^ -o $@

$(BUILD_DIR)/tests/check_xnet_hle: tests/check_xnet_hle.c src/xnet_hle.c
	@mkdir -p $(dir $@)
	$(CC) -std=c11 $(OPT) -Wall -Wextra -Isrc $^ -lpthread -o $@

$(BUILD_DIR)/tests/check_overlay_config: tests/check_overlay_config.c src/overlay_config.c
	@mkdir -p $(dir $@)
	$(CC) -std=c11 $(OPT) -Wall -Wextra -Isrc $^ -lm -o $@

$(BUILD_DIR)/tests/check_overlay_draw: tests/check_overlay_draw.c src/overlay_draw.c
	@mkdir -p $(dir $@)
	$(CC) -std=c11 $(OPT) -Wall -Wextra -Isrc $^ -lm -o $@

$(BUILD_DIR)/tests/check_overlay_widgets: tests/check_overlay_widgets.c src/overlay_menu.c src/overlay_draw.c src/overlay_config.c src/gpu_shader_jit_gl.c
	@mkdir -p $(dir $@)
	$(CC) -std=gnu11 $(OPT) -Wall -Wextra $(INC_DIRS) $(PKG_CFLAGS) $^ -o $@ $(PKG_LIBS) -lm

$(BUILD_DIR)/tests/xbox_kernel_path: ../tools/xboxrecomp/tests/kernel_path/test_main.c $(RUNTIME_LIB)
	@mkdir -p $(dir $@)
	$(CC) $(HOST_CFLAGS) $< $(RUNTIME_LIB) -o $@ $(LDFLAGS)

$(BUILD_DIR)/tests/xbox_input_map: ../tools/xboxrecomp/tests/input_map/test_main.c $(BUILD_DIR)/obj/host/tools/xboxrecomp/src/input/input_map.o $(BUILD_DIR)/obj/host/tools/xboxrecomp/src/input/keyboard.o
	@mkdir -p $(dir $@)
	$(CC) $(HOST_CFLAGS) $^ -o $@ -lm

$(BUILD_DIR)/tests/xbox_input_keyboard_sdl: ../tools/xboxrecomp/tests/input_keyboard_sdl/test_main.c $(BUILD_DIR)/obj/host/tools/xboxrecomp/src/input/keyboard_sdl.o $(BUILD_DIR)/obj/host/tools/xboxrecomp/src/input/keyboard.o $(BUILD_DIR)/obj/host/tools/xboxrecomp/src/input/input_map.o
	@mkdir -p $(dir $@)
	$(CC) $(HOST_CFLAGS) $^ -o $@ $(PKG_LIBS) -lm

$(BUILD_DIR)/tests/xbox_apu_%: ../tools/xboxrecomp/tests/apu_%/test_main.c $(RUNTIME_LIB)
	@mkdir -p $(dir $@)
	$(CC) $(HOST_CFLAGS) $< $(RUNTIME_LIB) -o $@ $(LDFLAGS)

$(BUILD_DIR)/tests/xbox_mmx_helpers: ../tools/xboxrecomp/tests/mmx_helpers/test_main.c
	@mkdir -p $(dir $@)
	$(CC) $(HOST_CFLAGS) $^ -o $@ -lm

$(BUILD_DIR)/tests/xbox_xmm_helpers: ../tools/xboxrecomp/tests/xmm_helpers/test_main.c
	@mkdir -p $(dir $@)
	$(CC) $(HOST_CFLAGS) $^ -o $@ -lm

clean:
	rm -rf $(BUILD_DIR)

-include $(shell find $(BUILD_DIR)/obj/host -name '*.d' 2>/dev/null)
