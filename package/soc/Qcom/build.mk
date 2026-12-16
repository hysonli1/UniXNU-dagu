# Layer 1 Qualcomm SoC base (RPMh, SPMI, GCC, TLMM, GENI, IPC, SCM/PAS, Apps SMMU)
DEPS         := Common
OVERLAP_WITH := Common
PROBE_TYPES  := cxx,c
IQUOTES      := core/Common .
INCS         := clk geni ipc pinctrl rpmh scm smmu spmi core/Common/mmio

SRCS := \
	rpmh/DaguRpmh.cpp spmi/DaguSpmiV5.cpp clk/QcomClk.cpp pinctrl/QcomTlmm.cpp \
	geni/QcomGeniI2cBus.cpp scm/QcomScm.cpp scm/QcomPas.cpp \
	smmu/IoSmmuPgtable.cpp smmu/QcomAppsSmmu.cpp \
	geni/QcomGeniSe.c geni/QcomGeniI2c.c geni/QcomGeniSpi.c \
	scm/QcomMdt.c ipc/QcomSmem.c ipc/QcomSmp2p.c ipc/QcomGlink.c ipc/QcomQmp.c

EXPORTS := qcom_i2c_bus_xfer qcom_geni_spi_init qcom_smem_find qcom_glink_channel qcom_qmp_init
include $(BUILD_MODULE)
