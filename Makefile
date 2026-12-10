CC      ?= cc
DEBUG   ?= 0
SANDEC_DEBUG ?= 0
SHADERC ?= 0
ZLIB    ?= 0
NATIVE  ?= 1

ifeq ($(DEBUG),1)
OPTFLAGS := -O1 -ggdb3 -gdwarf-5
else
OPTFLAGS := -O3
endif

CFLAGS  ?= $(OPTFLAGS) -std=c23 -pipe -Wall -pedantic -Wextra
INC     := -I/usr/include/SDL3
LIBS    := -lSDL3

ifeq ($(NATIVE),1)
CFLAGS  += -march=native -mtune=native
endif

# GCC PR120120: with this gcc-16+ generate *much* faster code for codec47/bl16
CFLAGS  += -fno-optimize-sibling-calls

ifeq ($(SANDEC_DEBUG),1)
CFLAGS  += -DSANDEC_DEBUG
endif

ifeq ($(SHADERC),1)
CFLAGS  += -DHAVE_SHADERC
LIBS    += -lshaderc_shared
endif

ifeq ($(ZLIB),1)
CFLAGS  += -DHAVE_ZLIB
LIBS    += -lz
endif

FOBJS = \
	sandec.o \
	sanplay.o

BUILD_SIG := $(CC)|$(CFLAGS)|$(INC)|$(LIBS)

.PHONY: clean all

all: sanplay

# Force object rebuild whenever compiler flags or defines change
.buildflags: FORCE
	@printf '%s\n' "$(BUILD_SIG)" | cmp -s - $@ || printf '%s\n' "$(BUILD_SIG)" > $@

.PHONY: FORCE

sanplay: $(FOBJS)
	$(CC) $(CFLAGS) -o $@ $(FOBJS) $(LIBS)

%.o: %.c .buildflags
	$(CC) $(CFLAGS) $(INC) -o $@ -c $<

clean:
	@rm -f sanplay $(FOBJS) .buildflags *~ *.rej *.orig
	
help:
	@echo "SANDEC_DEBUG ZLIB SHADERC"
