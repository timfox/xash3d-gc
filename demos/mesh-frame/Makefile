# One Pipe Dream mesh, one frame: indexed GX display list + HW steel specular.
.SUFFIXES:
ifeq ($(strip $(DEVKITPPC)),)
$(error "Please set DEVKITPPC in your environment. export DEVKITPPC=<path to>devkitPPC")
endif

include $(DEVKITPPC)/gamecube_rules

TARGET		:=	mesh-frame
BUILD		:=	build
SOURCES		:=	source
DATA		:=	data
INCLUDES	:=
ROOT		:=	$(abspath $(CURDIR)/../..)
SUSHI		?=	$(ROOT)/assets/pipedream/extracted/ATI Demos/PipeDream/Sushi.ati
MP3		?=	$(ROOT)/assets/pipedream/extracted/ATI Demos/PipeDream/Audio/AnimusicIntro.mp3
empty		:=
space		:=	$(empty) $(empty)
SUSHI_DEP	:=	$(subst $(space),\ ,$(SUSHI))
MP3_DEP		:=	$(subst $(space),\ ,$(MP3))

CFLAGS	:=	-g -O2 -Wall -Wextra $(MACHDEP) $(INCLUDE)
LDFLAGS	:=	-g $(MACHDEP) -Wl,-Map,$(notdir $@).map
LIBS	:=	-lasnd -lmad -logc -lm
LIBDIRS	:=

ifneq ($(BUILD),$(notdir $(CURDIR)))

export OUTPUT	:=	$(CURDIR)/$(TARGET)
export VPATH	:=	$(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) \
					$(foreach dir,$(DATA),$(CURDIR)/$(dir))
export DEPSDIR	:=	$(CURDIR)/$(BUILD)

CFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
BINFILES	:=	$(foreach dir,$(DATA),$(notdir $(wildcard $(dir)/*.bin)))

export LD	:=	$(CC)
export OFILES_BIN	:=	$(addsuffix .o,$(BINFILES))
export OFILES_SOURCES := $(CFILES:.c=.o)
export OFILES := $(OFILES_BIN) $(OFILES_SOURCES)
export HFILES := $(addsuffix .h,$(subst .,_,$(BINFILES)))
export INCLUDE	:=	$(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
					-I$(CURDIR)/$(BUILD) \
					-I$(LIBOGC_INC)
export LIBPATHS	:=	-L$(LIBOGC_LIB)

.PHONY: all clean $(BUILD)

all: data/marimba_mesh.bin data/animusic_intro.bin data/balls.bin data/flypath.bin data/room.bin data/lights.bin data/surface.bin $(BUILD)

data/marimba_mesh.bin: $(ROOT)/tools/sushi-probe/sushi_probe.py $(SUSHI_DEP)
	@mkdir -p data
	python3 $(ROOT)/tools/sushi-probe/sushi_probe.py "$(SUSHI)" \
		--scene --export-gx $@

data/animusic_intro.bin: $(MP3_DEP)
	@mkdir -p data
	cp "$(MP3)" $@
	truncate -s +8 $@

data/balls.bin data/flypath.bin: $(ROOT)/tools/sushi-probe/export_show.py $(ROOT)/tools/sushi-probe/sushi_probe.py $(SUSHI_DEP)
	@mkdir -p data
	python3 $(ROOT)/tools/sushi-probe/export_show.py

data/room.bin data/lights.bin: $(ROOT)/tools/sushi-probe/export_room.py $(ROOT)/tools/sushi-probe/scene_read.py $(SUSHI_DEP)
	@mkdir -p data
	python3 $(ROOT)/tools/sushi-probe/export_room.py

data/surface.bin: $(ROOT)/tools/sushi-probe/export_surface.py $(ROOT)/tools/sushi-probe/export_room.py $(ROOT)/tools/sushi-probe/sushi_probe.py $(SUSHI_DEP)
	@mkdir -p data
	python3 $(ROOT)/tools/sushi-probe/export_surface.py

$(BUILD): data/marimba_mesh.bin data/animusic_intro.bin data/balls.bin data/flypath.bin data/room.bin data/lights.bin data/surface.bin
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

clean:
	@echo clean ...
	@rm -fr $(BUILD) $(OUTPUT).elf $(OUTPUT).dol data/marimba_mesh.bin data/animusic_intro.bin data/balls.bin data/flypath.bin data/room.bin data/lights.bin data/surface.bin

else

# The parent snapshots BINFILES before the export recipe runs. Recompute here.
PARENT		:=	$(abspath $(CURDIR)/..)
BINFILES	:=	$(filter-out room.bin lights.bin surface.bin,$(notdir $(wildcard $(PARENT)/data/*.bin)))
CFILES		:=	$(notdir $(wildcard $(PARENT)/source/*.c))
OFILES_BIN	:=	$(addsuffix .o,$(BINFILES))
OFILES_SOURCES	:=	$(CFILES:.c=.o)
OFILES		:=	$(OFILES_BIN) $(OFILES_SOURCES) room_blob.o
HFILES		:=	$(addsuffix .h,$(subst .,_,$(BINFILES)))

$(OUTPUT).dol: $(OUTPUT).elf
$(OUTPUT).elf: $(OFILES)
$(OFILES_SOURCES) : $(HFILES)

%.bin.o %_bin.h : %.bin
	@echo $(notdir $<)
	@$(bin2o)

room_blob.o: $(PARENT)/source/room_blob.S $(PARENT)/data/room.bin $(PARENT)/data/lights.bin $(PARENT)/data/surface.bin
	@echo room_blob.S
	@$(CC) $(MACHDEP) -c $< -o $@

-include $(DEPSDIR)/*.d

endif
