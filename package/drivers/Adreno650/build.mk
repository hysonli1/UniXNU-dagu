# Unified Adreno 650 GPU module: kernel + GMU/AdrenoFirmware kits + AGXAccelerator staging + firmware blobs
DEPS    := Common Qcom
DEFINES := DAGU_GPU_KERNEL=1
FLAGS   := -Wno-c99-designator -Wno-reorder-init-list -Wno-deprecated-declarations
INCS    := include kernel kernel/board kernel/smmu kernel/memory kernel/gmu \
           kernel/cp kernel/irq kernel/zap services services/bo diag \
           $(SM8250_KIT) $(ADRENO_KIT)

_A650_GMU_C   := $(OBJ_ROOT)/Adreno650/DaguA650Firmware.c
_A650_ZAP_CPP := $(OBJ_ROOT)/Adreno650/DaguA650ZapFirmware.cpp
_A650_BIND_O  := $(OBJ_ROOT)/Adreno650/accelerator-bindings.o

$(_A650_GMU_C): $(wildcard $(DEVICE)/package/drivers/Adreno650/firmware/*)
	@echo "  GEN   [Adreno650] DaguA650Firmware.c + DaguA650ZapFirmware.cpp"
	@$(DAGU_CC) --device "$(DEVICE)" gen-a650-fw --out-gmu "$(_A650_GMU_C)" --out-zap "$(_A650_ZAP_CPP)"
$(_A650_ZAP_CPP): $(_A650_GMU_C) ; @true

$(_A650_BIND_O): $(DEVICE)/package/drivers/Adreno650/docs/ioaccelerator-base-abi.json
	@echo "  AS    [Adreno650] accelerator-bindings.o"
	@$(DAGU_CC) --device "$(DEVICE)" gen-aliases --json "$<" --out "$@" \
		--map __ZN15IOAcceleratorESC2EPK11OSMetaClass="protected_compatible_constructor_aliases[0]" \
		--map __ZN15IOAcceleratorESD2Ev="nondeleting_destructor" \
		--map __ZN15IOAcceleratorES10gMetaClassE="metaclass"

SRCS := \
	kernel/GpuDevice.cpp kernel/GpuPlatformData.cpp \
	kernel/board/A650Board.cpp kernel/board/A650Io.cpp kernel/board/A650PlatformData.cpp \
	kernel/board/A650KernelIo.cpp kernel/board/A650Hwcg.cpp kernel/board/A650Power.cpp \
	kernel/smmu/A650Smmu.cpp kernel/smmu/A650SmmuPageTable.cpp kernel/smmu/A650PtPool.cpp \
	kernel/gmu/A650GmuAdapter.cpp kernel/gmu/A650GmuColdStart.cpp \
	kernel/cp/A650Cp.cpp kernel/cp/A650Ring.cpp kernel/cp/A650Submit.cpp \
	kernel/irq/A650Irq.cpp kernel/zap/A650Zap.cpp kernel/memory/A650Memory.cpp \
	kernel/DaguGpuEntry.cpp services/bo/A650BoArena.cpp services/bo/A650BoCache.cpp \
	diag/A650Diag.cpp diag/DaguTrace.cpp \
	$(SM8250_KIT)/A650Gmu.c $(SM8250_KIT)/A650GmuPower.c $(SM8250_KIT)/A650GmuRegions.c \
	$(ADRENO_KIT)/AdrenoFirmware.c $(ADRENO_KIT)/AdrenoHfi.c \
	$(ADRENO_KIT)/AdrenoHfiStartup.c $(ADRENO_KIT)/AdrenoHfiVotes.c \
	$(_A650_GMU_C) $(_A650_ZAP_CPP)

CTOR_SRCS        := kernel/DaguGpuBringUpService.cpp services/A650Publish.cpp services/A650UserClient.cpp
STAGE_SRCS       := services/AGXAccelerator.cpp
STAGE_CHECK_TEXT := 1
EXTRA_OBJS       := $(_A650_BIND_O)
EXPORTS          := A650GmuColdStart dagu_platform_late_init dagu_accelerator_allocate
include $(BUILD_MODULE)
