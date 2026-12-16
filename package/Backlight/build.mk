# Dual KTZ8866 panel backlight driver (split from Display)
DEPS       := Common _Qcom
INCS       := _Qcom Common/mmio $(TREE)/.cache/xnu-work/osfmk
SRCS       := DualKtz8866.cpp DaguBacklightProbe.cpp
STAGE_SRCS := DaguBacklight.cpp
EXPORTS    := dagu_backlight_probe dagu_backlight_start
include $(BUILD_MODULE)
