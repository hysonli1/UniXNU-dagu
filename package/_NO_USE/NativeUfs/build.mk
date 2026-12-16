# Vendored NativeUfs storage driver (output libNativeUfs.a; wired via dagu-ufs-archive-path.patch)
EXTRA_DEPS   := $(wildcard $(TREE)/build/ram-block/NativeRamBlock.o)
CUSTOM_BUILD := $(PYTHON) $(DEVICE)/scripts/dagu/dagu-ufs-native.py
include $(BUILD_MODULE)
