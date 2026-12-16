# UfsDisk: single 47 GiB APFS container over UFS LUN 0 `unixnu` (output libUfsDisk.a).
#
# Replaces the legacy three-container package/NativeUfs/ driver, which stays in the tree unmodified so
# Wave 2 can switch back with two edits (scripts/dagu/dagu.mk, configs/dagu_defconfig).
# The archive path is explicit because configs/dagu_defconfig points
# CONFIG_XNU_NATIVE_UFS_ARCHIVE at it ({tree}/build/dagu/libUfsDisk.a).
#
# The build is a custom script, not the generic dagu-cc.py rule: it must compile the pinned
# IOStorageFamily IOBlockStorageDevice.cpp with TARGET_OS_OSX=0 (190-slot iOS ABI), rewrite that
# file's registration macro, strip the class initializers from __DATA,__mod_init_func and globalize
# the ones UfsBootstrap.cpp calls by name. See package/UfsDisk/ARCHITECTURE.md section 7.
ARCHIVE      := $(TREE)/build/dagu/libUfsDisk.a
EXTRA_DEPS   := $(wildcard $(TREE)/build/ram-block/NativeRamBlock.o)
CUSTOM_BUILD := $(PYTHON) $(DEVICE)/scripts/dagu/dagu-ufs-disk.py
include $(BUILD_MODULE)
