# SM8250-AC EPSS CPU frequency scaling
DEPS    := Common
INCS    := epss
SRCS    := epss/DaguEpss.cpp
EXPORTS := dagu_epss_init dagu_epss_handle_command dagu_epss_sample_cpu_load
include $(BUILD_MODULE)
