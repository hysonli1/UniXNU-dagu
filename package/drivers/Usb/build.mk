# USB CDC debug console + usbmux + host marker
DEPS := Common Qcom Board
INCS := core/Common/init core/Board soc/Qcom soc/Qcom/rpmh core/Common/mmio

# The archive name is the defconfig contract: CONFIG_XNU_EXTRA_LD_ARCHIVES force-loads
# {tree}/build/dagu/libUsb.a (the module directory used to be UsbDagu/build.mk -> libUsbDagu.a).
ARCHIVE := $(OUT_DIR)/libUsb.a

FLAGS := -Wno-c99-designator -Wno-reorder-init-list -Wno-deprecated-declarations \
         -Wno-deprecated-volatile -Wno-unused-function \
         -fno-sanitize=signed-integer-overflow -mgeneral-regs-only

STRIP_SRCS := DaguUsbCdc.cpp DaguUsbMux.cpp
CTOR_SRCS  := DaguUsbHostMarker.cpp
EXPORTS    := dagu_usb_debug_probe
include $(BUILD_MODULE)
