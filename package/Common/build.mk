# Layer 0 common library (DebugUtil, MMIO, init/cmd registries, HWMonitor v3, FAT32)
PROBE_TYPES := cxx,c
IQUOTES     := . DebugUtil fs mmio
INCS        := DebugUtil fs hwmonitor init mmio

HWMON_FLAGS := -Wno-c99-designator -Wno-reorder-init-list -Wno-deprecated-declarations \
               -Wno-deprecated-volatile -Wno-unused-function \
               -fno-sanitize=signed-integer-overflow -mgeneral-regs-only

SRCS := \
	DebugUtil/DebugUtil.cpp DebugUtil/DebugTrace.cpp DebugUtil/DebugConsole.cpp DebugUtil/DaguCmdRegistry.cpp \
	mmio/DaguMmio.cpp init/DaguInitTable.cpp \
	hwmonitor/core/HwMonRegistry.cpp hwmonitor/core/KlogRing.cpp hwmonitor/core/HwMonLogHub.cpp \
	hwmonitor/export/HwMonSysctl.cpp hwmonitor/export/HwMonConsole.cpp \
	hwmonitor/providers/HwMonSysProviders.cpp hwmonitor/hud/DaguHud.cpp \
	fs/DaguFatFs.c

FLAGS_HwMonRegistry     := $(HWMON_FLAGS)
FLAGS_KlogRing          := $(HWMON_FLAGS)
FLAGS_HwMonLogHub       := $(HWMON_FLAGS)
FLAGS_HwMonSysctl       := $(HWMON_FLAGS)
FLAGS_HwMonConsole      := $(HWMON_FLAGS)
FLAGS_HwMonSysProviders := $(HWMON_FLAGS)
FLAGS_DaguHud           := $(HWMON_FLAGS)

EXPORTS := dagu_fat_mount dagu_init_register dagu_cmd_register hw_mon_init hw_mon_register_value
include $(BUILD_MODULE)
