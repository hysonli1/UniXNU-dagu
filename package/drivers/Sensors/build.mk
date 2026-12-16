# Sensors hub + Hall lid switch + staged IOHIDDevice publisher
DEPS                 := Display Common Qcom
INCS                 := hub qcom/hall simulated/motion core/Common/mmio soc/Qcom \
                        $(TREE)/build/native-legacy-display
SRCS                 := hub/DaguSensorHub.cpp hub/DaguSensorHubProbe.cpp qcom/hall/DaguHall.cpp qcom/hall/DaguLidClamshell.cpp
STAGE_SRCS           := simulated/motion/DaguSensorHid.cpp
EXPORTS              := dagu_sensors_probe dagu_sensors_handle_command
FORBID_IMPORTS_PLAIN := OSMetaClass::preModLoad OSMetaClass::postModLoad
include $(BUILD_MODULE)
