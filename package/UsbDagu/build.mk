# USB CDC debug console + usbmux + host marker
DEPS := Common _Qcom Board
INCS := Common/init Board/dagu _Qcom _Qcom/rpmh Common/mmio

FLAGS := -Wno-c99-designator -Wno-reorder-init-list -Wno-deprecated-declarations \
         -Wno-deprecated-volatile -Wno-unused-function \
         -fno-sanitize=signed-integer-overflow -mgeneral-regs-only

STRIP_SRCS := DaguUsbCdc.cpp DaguUsbMux.cpp
CTOR_SRCS  := DaguUsbHostMarker.cpp
EXPORTS    := dagu_usb_debug_probe
include $(BUILD_MODULE)
