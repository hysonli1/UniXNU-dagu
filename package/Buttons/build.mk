# Physical volume/power keys
DEPS    := Common
SRCS    := DaguButtonsRuntime.cpp DaguButtonsProbe.cpp
EXPORTS := dagu_buttons_probe dagu_buttons_runtime_start
include $(BUILD_MODULE)
