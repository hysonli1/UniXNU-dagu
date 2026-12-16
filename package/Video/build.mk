# Unified Video module: IRIS2 HFI/codec/core + AppleD5500/VtParavirt services + PAS9 firmware
DEPS         := Common _Qcom
CUSTOM_BUILD := $(PYTHON) $(DEVICE)/scripts/dagu/dagu-media-video.py
include $(BUILD_MODULE)
