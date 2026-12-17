# Sensors hub + Hall lid switch + staged IOHIDDevice sink (motion / compass / temperature)
# + the S3-0 SLPI/SSC cease-loss probe (qcom/slpi, behind `sensor.slpi [run]`)
DEPS                 := Display Common Qcom
INCS                 := hub sink qcom/hall qcom/tsens qcom/adc simulated/motion core/Common/mmio soc/Qcom \
                        qcom/slpi soc/Qcom/ipc \
                        $(TREE)/build/native-legacy-display
SRCS                 := hub/DaguSensorHub.cpp hub/DaguSensorHubProbe.cpp qcom/hall/DaguHall.cpp qcom/hall/DaguLidClamshell.cpp \
                        qcom/tsens/DaguTsens.cpp qcom/adc/DaguAdc5.cpp qcom/slpi/DaguSlpiProbe.cpp
STAGE_SRCS           := sink/DaguSensorHidSink.cpp
EXPORTS              := dagu_sensors_probe dagu_sensors_handle_command
FORBID_IMPORTS_PLAIN := OSMetaClass::preModLoad OSMetaClass::postModLoad
include $(BUILD_MODULE)
