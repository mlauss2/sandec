CC            ?= cc
DEBUG         ?= 0
SANDEC_DEBUG  ?= 0
SHADERC       ?= 0
ZLIB          ?= 0
PGO           ?= 0
PGO_DIR       ?= .pgo
PGO_VIDS      ?= vids
LLVM_PROFDATA ?= llvm-profdata
PERF          ?= perf
PERF_RUNS     ?= 3

EMSCRIPTEN    ?= 0
EMCC          ?= emcc
EMS_OUT       ?= sanplay.html
EMS_SHELL     ?= sanplay_web.html
EMS_SDL3_DIR  ?=
EMS_PRELOAD   ?=

ifeq ($(EMSCRIPTEN),1)
ifneq ($(SHADERC),0)
$(error SHADERC=1 is not supported with EMSCRIPTEN=1)
endif
ifneq ($(PGO),0)
$(error PGO is not supported with EMSCRIPTEN=1)
endif

CC      := $(EMCC)
TARGET  := $(EMS_OUT)

ifeq ($(DEBUG),1)
OPTFLAGS := -O1 -g
else
OPTFLAGS := -O3
endif

CFLAGS  ?= $(OPTFLAGS) -std=c23 -Wall -pedantic -Wextra

ifneq ($(EMS_SDL3_DIR),)
INC     := -I$(EMS_SDL3_DIR)/include
LIBS    := -L$(EMS_SDL3_DIR)/lib -lSDL3
else
CFLAGS  += -sUSE_SDL=3
INC     :=
LIBS    :=
endif

LDFLAGS += -sALLOW_MEMORY_GROWTH=1 \
	   -sINITIAL_MEMORY=67108864 \
	   -sFORCE_FILESYSTEM=1 \
	   -sMAX_WEBGL_VERSION=2 \
	   -sEXPORTED_RUNTIME_METHODS=ccall,FS

ifneq ($(EMS_SHELL),)
LDFLAGS     += --shell-file $(EMS_SHELL)
TARGET_DEPS := $(EMS_SHELL)
endif

ifeq ($(ZLIB),1)
CFLAGS  += -DHAVE_ZLIB -sUSE_ZLIB=1
LDFLAGS += -sUSE_ZLIB=1
endif

ifneq ($(EMS_PRELOAD),)
LDFLAGS += --preload-file $(EMS_PRELOAD)
endif

else	# native build

TARGET   := sanplay
IS_CLANG := $(findstring clang,$(shell $(CC) --version 2>/dev/null))

ifeq ($(DEBUG),1)
OPTFLAGS := -O1 -ggdb3 -gdwarf-5
else
OPTFLAGS := -O3
endif

CFLAGS  ?= $(OPTFLAGS) -std=c23 -pipe -Wall -pedantic -Wextra -march=native -mtune=native
INC     := -I/usr/include/SDL3
LIBS    := -lSDL3
LDFLAGS ?=

# GCC PR120120: with this gcc-16+ generate *much* faster code for codec47/bl16
CFLAGS  += -fno-optimize-sibling-calls

ifeq ($(SHADERC),1)
CFLAGS  += -DHAVE_SHADERC
LIBS    += -lshaderc_shared
endif

PGO_FIND_EXTS := -iname '*.san' -o -iname '*.anm' -o -iname '*.sad'

ifeq ($(ZLIB),1)
CFLAGS  += -DHAVE_ZLIB
LIBS    += -lz
PGO_FIND_EXTS += -o -iname '*.znm'
endif

ifeq ($(PGO),gen)
CFLAGS  += -fprofile-generate=$(PGO_DIR)
else ifeq ($(PGO),use)
ifneq ($(IS_CLANG),)
CFLAGS  += -fprofile-use=$(PGO_DIR)/default.profdata
else
CFLAGS  += -fprofile-use=$(PGO_DIR) -fprofile-correction
endif
endif

endif	# EMSCRIPTEN

ifeq ($(SANDEC_DEBUG),1)
CFLAGS  += -DSANDEC_DEBUG
endif

FOBJS = \
	sandec.o \
	sanplay.o

BUILD_SIG := $(EMSCRIPTEN)|$(CC)|$(CFLAGS)|$(INC)|$(LDFLAGS)|$(LIBS)

.PHONY: clean all pgo pgo-train pgo-clean perfcomp help FORCE

all: $(TARGET)

# Force object rebuild whenever compiler flags or defines change
.buildflags: FORCE
	@printf '%s\n' "$(BUILD_SIG)" | cmp -s - $@ || printf '%s\n' "$(BUILD_SIG)" > $@

$(TARGET): $(FOBJS)
	$(CC) $(CFLAGS) -o $@ $(FOBJS) $(LDFLAGS) $(LIBS)

%.o: %.c .buildflags
	$(CC) $(CFLAGS) $(INC) -o $@ -c $<

pgo:
	@rm -rf "$(PGO_DIR)"
	@mkdir -p "$(PGO_DIR)"
	$(MAKE) PGO=gen sanplay
	$(MAKE) pgo-train
ifneq ($(IS_CLANG),)
	$(LLVM_PROFDATA) merge -output="$(PGO_DIR)/default.profdata" "$(PGO_DIR)"/*.profraw
endif
	$(MAKE) PGO=use sanplay

pgo-train:
	@if [ -z "$$(find "$(PGO_VIDS)" -type f \( $(PGO_FIND_EXTS) \) | head -n 1)" ]; then \
		echo "Error: no training videos found in $(PGO_VIDS)" >&2; \
		exit 1; \
	fi
	@find "$(PGO_VIDS)" -type f \( $(PGO_FIND_EXTS) \) -exec ./sanplay -2 {} +

pgo-clean:
	@rm -rf "$(PGO_DIR)"

perfcomp:
	@command -v "$(PERF)" >/dev/null 2>&1 || { echo "Error: $(PERF) not found, linux-only" >&2; exit 1; }
	@if [ -z "$$(find "$(PGO_VIDS)" -type f \( $(PGO_FIND_EXTS) \) | head -n 1)" ]; then \
		echo "err: put some san/anm files in folder $(PGO_VIDS)" >&2; \
		exit 1; \
	fi
	$(MAKE) PGO=0 sanplay
	@cp sanplay .sanplay.base
	$(MAKE) pgo
	@cp sanplay .sanplay.pgo
	@echo "perfcomp warmup..."
	@find "$(PGO_VIDS)" -type f \( $(PGO_FIND_EXTS) \) -exec ./.sanplay.base -2 {} + >/dev/null
	@echo "perfcomp baseline ($(PERF_RUNS)x)..."
	@t0=$$(date +%s%N); \
	LC_ALL=C find "$(PGO_VIDS)" -type f \( $(PGO_FIND_EXTS) \) -exec \
		$(PERF) stat -r $(PERF_RUNS) -x, -e instructions,cycles -o .perf.base \
		./.sanplay.base -2 {} + >/dev/null; \
	t1=$$(date +%s%N); \
	printf '%s,,wall_time\n' "$$(((t1 - t0) / $(PERF_RUNS)))" >> .perf.base
	@echo "perfcomp PGO ($(PERF_RUNS)x)..."
	@t0=$$(date +%s%N); \
	LC_ALL=C find "$(PGO_VIDS)" -type f \( $(PGO_FIND_EXTS) \) -exec \
		$(PERF) stat -r $(PERF_RUNS) -x, -e instructions,cycles -o .perf.pgo \
		./.sanplay.pgo -2 {} + >/dev/null; \
	t1=$$(date +%s%N); \
	printf '%s,,wall_time\n' "$$(((t1 - t0) / $(PERF_RUNS)))" >> .perf.pgo
	@LC_ALL=C awk -F, ' \
		FNR==NR { \
			if ($$1 ~ /^[0-9.]+$$/) { \
				if ($$3 ~ /instructions/) bi += $$1; \
				if ($$3 ~ /cycles/)       bc += $$1; \
				if ($$3 ~ /wall_time/)    bt += $$1; \
			} \
			next \
		} \
		{ \
			if ($$1 ~ /^[0-9.]+$$/) { \
				if ($$3 ~ /instructions/) pi += $$1; \
				if ($$3 ~ /cycles/)       pc += $$1; \
				if ($$3 ~ /wall_time/)    pt += $$1; \
			} \
		} \
		END { \
			if (!bi || !bc || !bt || !pi || !pc || !pt) { \
				print "err: perf cntrs missing" > "/dev/stderr"; \
				exit 1; \
			} \
			bipc = bi / bc; pipc = pi / pc; \
			bt_s = bt / 1e9; pt_s = pt / 1e9; \
			printf "\n%-22s %16s %16s %12s\n", "Metric", "Baseline", "PGO", "Delta"; \
			printf "%-22s %16s %16s %12s\n", "----------------------", "----------------", "----------------", "------------"; \
			printf "%-22s %16.0f %16.0f %+11.2f%%\n", "CPU insns total", bi, pi, (pi - bi) / bi * 100; \
			printf "%-22s %16.0f %16.0f %+11.2f%%\n", "CPU cycles",          bc, pc, (pc - bc) / bc * 100; \
			printf "%-22s %15.3fs %15.3fs %+11.2f%%\n", "wall-clock time",     bt_s, pt_s, (pt_s - bt_s) / bt_s * 100; \
			printf "%-22s %16.3f %16.3f %+11.2f%%\n", "insns-per-cycle (IPC)", bipc, pipc, (pipc - bipc) / bipc * 100; \
		}' .perf.base .perf.pgo
	@rm -f .sanplay.base .sanplay.pgo .perf.base .perf.pgo

clean: pgo-clean
	@rm -f sanplay $(EMS_OUT) $(basename $(EMS_OUT)).js \
		$(basename $(EMS_OUT)).wasm $(basename $(EMS_OUT)).wasm.map \
		$(basename $(EMS_OUT)).data .sanplay.base .sanplay.pgo \
		.perf.base .perf.pgo $(FOBJS) .buildflags *~ *.rej *.orig

help:
	@echo "Targets: all (default), pgo, pgo-clean, perfcomp, clean"
	@echo "Options: CC DEBUG SANDEC_DEBUG SHADERC ZLIB PGO_VIDS PGO_DIR LLVM_PROFDATA PERF PERF_RUNS"
	@echo "         EMSCRIPTEN EMCC EMS_OUT EMS_SDL3_DIR EMS_PRELOAD"
