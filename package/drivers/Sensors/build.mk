# Sensors hub + Hall lid switch + staged IOHIDDevice sink (motion / compass / temperature)
# + the S3-0 SLPI/SSC cease-loss probe (qcom/slpi, behind `sensor.slpi [run]`)
# + the S3-FastRPC Wave 1B engine and its reverse apps_std file service
#   (qcom/slpi/fastrpc, behind `sensor.slpi fastrpc`)
DEPS                 := Display Common Qcom
INCS                 := hub sink qcom/hall qcom/tsens qcom/adc simulated/motion core/Common/mmio soc/Qcom \
                        qcom/slpi qcom/slpi/fastrpc soc/Qcom/ipc \
                        soc/Qcom/smmu \
                        $(TREE)/build/native-legacy-display
SRCS                 := hub/DaguSensorHub.cpp hub/DaguSensorHubProbe.cpp qcom/hall/DaguHall.cpp qcom/hall/DaguLidClamshell.cpp \
                        qcom/tsens/DaguTsens.cpp qcom/adc/DaguAdc5.cpp qcom/slpi/DaguSlpiProbe.cpp \
                        qcom/slpi/fastrpc/DaguSlpiFastRpc.cpp
STAGE_SRCS           := sink/DaguSensorHidSink.cpp
# The FastRPC engine is kernel context: keep it off the FP/SIMD register file entirely (the
# project convention package/core/Common and package/drivers/Usb already set module-wide). Only
# this one TU takes it, so the rest of the module's flags stay exactly as they were; with it the
# compiler cannot vectorise DaguSlpiHexFs.h's 4-byte string compares into `ldur s0` / `fmov`.
FLAGS_DaguSlpiFastRpc := -mgeneral-regs-only
FLAGS_DaguSlpiProbe   := -mgeneral-regs-only
FLAGS_DaguSensorHub   := -mgeneral-regs-only
EXPORTS              := dagu_sensors_probe dagu_sensors_handle_command
FORBID_IMPORTS_PLAIN := OSMetaClass::preModLoad OSMetaClass::postModLoad
include $(BUILD_MODULE)
