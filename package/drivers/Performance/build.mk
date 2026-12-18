# SM8250-AC EPSS CPU frequency scaling + unified thermal caps + 50 ms CPU DVFS governor
DEPS    := Common
INCS    := epss thermal governor
SRCS    := epss/DaguEpss.cpp thermal/DaguThermal.cpp governor/DaguCpuDvfs.cpp
EXPORTS := dagu_epss_init dagu_epss_handle_command dagu_epss_sample_cpu_load \
           dagu_epss_is_ready dagu_epss_get_boot_mode dagu_epss_get_current_mhz \
           dagu_epss_read_actual_mhz dagu_epss_set_domain_mhz \
           dagu_thermal_init dagu_thermal_poll_once dagu_thermal_get_caps \
           dagu_cpu_dvfs_init dagu_cpu_dvfs_set_enabled dagu_cpu_dvfs_is_enabled \
           dagu_cpu_dvfs_format_status
include $(BUILD_MODULE)
