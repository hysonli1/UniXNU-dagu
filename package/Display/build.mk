# GOP legacy display + 21H461 IOHIDDevice header/bindings provider
DEPS         := Common _Qcom
ARCHIVE      := $(TREE)/build/native-legacy-display/libNativeLegacyDisplay.late.a
CUSTOM_BUILD := $(PYTHON) $(DEVICE)/scripts/dagu/dagu-gop-display.py --with-presenter
include $(BUILD_MODULE)
