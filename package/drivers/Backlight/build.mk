# Dual KTZ8866 panel backlight driver (split from Display)
DEPS       := Common Qcom
INCS       := soc/Qcom core/Common/mmio $(TREE)/.cache/xnu-work/osfmk
SRCS       := DualKtz8866.cpp DaguBacklightProbe.cpp
STAGE_SRCS := DaguBacklight.cpp
EXPORTS    := dagu_backlight_probe dagu_backlight_start dagu_backlight_display_restore
include $(BUILD_MODULE)
