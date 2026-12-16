# HX83121A touch digitizer (split from Display; uses Display's IOHIDDevice.h + bindings)
DEPS       := Display Common _Qcom
INCS       := Buttons _Qcom Common/mmio $(TREE)/build/native-legacy-display $(TREE)/.cache/xnu-work/osfmk
SRCS       := Hx83121.c DaguTouchRuntime.cpp DaguTouchProbe.cpp
STAGE_SRCS := DaguHidInput.cpp
EXPORTS    := dagu_touch_probe
include $(BUILD_MODULE)
