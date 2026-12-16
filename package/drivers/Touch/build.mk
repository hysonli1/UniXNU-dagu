# HX83121A touch digitizer (split from Display; uses Display's IOHIDDevice.h + bindings)
DEPS       := Display Common Qcom
INCS       := drivers/Buttons soc/Qcom core/Common/mmio \
              $(TREE)/build/native-legacy-display $(TREE)/.cache/xnu-work/osfmk
SRCS       := Hx83121.c DaguTouchRuntime.cpp DaguTouchProbe.cpp
STAGE_SRCS := DaguHidInput.cpp
EXPORTS    := dagu_touch_probe
include $(BUILD_MODULE)
