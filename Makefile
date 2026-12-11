ifeq ($(strip $(DEVKITPPC)),)
$(error "Please set DEVKITPPC in your environment")
endif

include $(DEVKITPPC)/wii_rules

TARGET   := wacom_cte440_demo
BUILD    := build
CXX      := powerpc-eabi-g++
ELF2DOL  := elf2dol

MACHDEP  := -DGEKKO -mrvl -mcpu=750 -meabi -mhard-float
CXXFLAGS := -O2 -Wall $(MACHDEP) -I$(LIBOGC_INC)
LDFLAGS  := $(MACHDEP) -L$(LIBOGC_LIB)
LIBS     := -lwiiuse -lbte -logc -lm

OBJS     := $(BUILD)/main.o

.PHONY: all clean dist

all: $(TARGET).dol

$(TARGET).dol: $(TARGET).elf
	$(ELF2DOL) $< $@

$(TARGET).elf: $(OBJS)
	$(CXX) $(LDFLAGS) -o $@ $(OBJS) $(LIBS)

$(BUILD)/%.o: %.cpp
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -rf $(BUILD) $(TARGET).elf $(TARGET).dol dist

dist: $(TARGET).dol
	@mkdir -p dist/apps/wacom_cte440
	cp $(TARGET).dol dist/apps/wacom_cte440/boot.dol
	cp icon.png meta.xml dist/apps/wacom_cte440/
	@echo "Ready to copy dist/apps/wacom_cte440 to your SD card!"
