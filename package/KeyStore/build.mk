# AppleKeyStoreState event publisher + probe (split from Display)
DEPS       := Common
INCS       := $(TREE)/.cache/xnu-work/osfmk
SRCS       := DaguKeyStoreProbe.cpp
STAGE_SRCS := $(TREE)/drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp
EXPORTS    := native_keystore_probe
include $(BUILD_MODULE)
