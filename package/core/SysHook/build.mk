# Layer 0.5 system-service hook (manifest union-mount + OS policy tables)
DEPS        := Common
PROBE_TYPES := cxx
IQUOTES     := core/Common
SRCS        := core/SysHookMount.cpp core/SysHookConsole.cpp core/DaguTrustCache.cpp profiles/SysHookProfileIpados17.cpp
EXPORTS     := dagu_syshook_mount_all dagu_syshook_handle_command dagu_syshook_sandbox_clients \
               dagu_syshook_gpu_metal_plugin_name dagu_syshook_gpu_metal_plugin_class dagu_syshook_get_mount_status \
               dagu_trust_cache_init
include $(BUILD_MODULE)
