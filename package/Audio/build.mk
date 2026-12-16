# Unified Audio module: ADSP PIL/APR/TDM/Mic/WCD/CS35L41 + CoreAudio HAL kernel service
DEPS := Common _Qcom
INCS := amp board dsp hal ipc kernel usb Common/mmio Common/fs _Qcom _Qcom/ipc _Qcom/scm _Qcom/smmu

SRCS := \
	kernel/DaguAudioProbe.cpp usb/DaguAudioCommands.cpp \
	amp/DaguAudioAmpProbe.cpp amp/DaguCs35l41Core.c \
	dsp/DaguAdspLoad.cpp dsp/DaguAudioLink.cpp dsp/DaguAudioTone.cpp \
	dsp/DaguAudioMic.cpp dsp/DaguAudioStream.cpp dsp/DaguSwrWcd.cpp dsp/DaguRpmhVote.cpp \
	ipc/DaguQ6Apr.c
CTOR_SRCS := hal/DaguAudioService.cpp

EXPORTS         := dagu_audio_probe dagu_audio_handle_command dagu_audio_service_publish
FORBID_IMPORTS  := OSMetaClass::preModLoad OSMetaClass::postModLoad
FORBID_PREFIXES := _qcom_geni_ _qcom_i2c_ _qcom_smem_ _qcom_smp2p_ _qcom_glink_ \
                   _qcom_qmp_ _qcom_mdt_ _qcomScm _qcomPas _dagu_fat_ __ZN9dagu_qcom12QcomAppsSmmu
FORBID_ALLOW    := _qcom_glink_open_apr
include $(BUILD_MODULE)
