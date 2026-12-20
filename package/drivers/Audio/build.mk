# Unified Audio module: ADSP PIL/APR/TDM/Mic/WCD/CS35L41 + CoreAudio HAL kernel service
DEPS := Common Qcom
INCS := amp board dsp ipc kernel userland usb core/Common/mmio core/Common/fs \
        soc/Qcom soc/Qcom/ipc soc/Qcom/scm soc/Qcom/smmu

SRCS := \
	kernel/DaguAudioProbe.cpp usb/DaguAudioCommands.cpp \
	amp/DaguAudioAmpProbe.cpp amp/DaguCs35l41Core.c \
	amp/DaguCs35l41DspCore.c amp/DaguCs35l41Dsp.cpp \
	dsp/DaguAdspLoad.cpp dsp/DaguAudioLink.cpp dsp/DaguAudioTone.cpp \
	dsp/DaguAudioMic.cpp dsp/DaguAudioStream.cpp dsp/DaguSwrWcd.cpp dsp/DaguRpmhVote.cpp \
	dsp/DaguAcdbParser.c dsp/DaguAcdb.cpp \
	ipc/DaguQ6Apr.c
CTOR_SRCS := kernel/DaguAudioService.cpp

EXPORTS         := dagu_audio_probe dagu_audio_handle_command dagu_audio_service_publish
FORBID_IMPORTS  := OSMetaClass::preModLoad OSMetaClass::postModLoad
FORBID_PREFIXES := _qcom_geni_ _qcom_i2c_ _qcom_smem_ _qcom_smp2p_ _qcom_glink_ \
                   _qcom_qmp_ _qcom_mdt_ _qcomScm _qcomPas _dagu_fat_ __ZN9dagu_qcom12QcomAppsSmmu
FORBID_ALLOW    := _qcom_glink_open_apr
include $(BUILD_MODULE)
