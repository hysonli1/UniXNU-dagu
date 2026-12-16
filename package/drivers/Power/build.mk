# Unified Power module: reset + RTC + fuel gauge / PMIC battery + charging
DEPS    := Common Qcom
INCS    := platform rtc battery battery/fuel battery/pmic battery/source charging \
           core/Common/mmio soc/Qcom
DEFINES := DAGU_RTC_BUILD_EPOCH=$(UTC_EPOCH)

SRCS := \
	platform/DaguPlatformReset.cpp rtc/DaguRtc.cpp \
	battery/DaguBatteryHub.cpp battery/fuel/DaguFuelGauge.cpp battery/pmic/DaguPmicPower.cpp \
	charging/DaguCharging.cpp
CTOR_SRCS := battery/source/DaguPowerSource.cpp

EXPORTS        := dagu_power_halt_restart_init dagu_rtc_init \
                  dagu_battery_probe dagu_battery_handle_command \
                  dagu_charging_init dagu_chg_handle_command
FORBID_DEFINED := dagu_epss_init dagu_epss_handle_command
FORBID_IMPORTS := OSMetaClass::preModLoad OSMetaClass::postModLoad \
                  dagu_sensor_get_battery_temp_dc dagu_sensors_probe dagu_sensors_handle_command
STRINGS        := power.battery.temp_deci_c
include $(BUILD_MODULE)
