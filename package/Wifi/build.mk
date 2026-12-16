# Wi-Fi PCIe0/QCA6390 probe + ath11k static runtime merge
DEPS         := Common _Qcom
CUSTOM_BUILD := $(PYTHON) $(DEVICE)/scripts/dagu/dagu-wifi.py
include $(BUILD_MODULE)
