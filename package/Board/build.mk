# Layer 2 board truth tables, boot init manifest, and console command manifest
DEPS := Common _Qcom
INCS := dagu Common/init _Qcom/smmu

BOARD_CMD_FLAGS := -Wno-c99-designator -Wno-reorder-init-list -Wno-deprecated-declarations \
                   -Wno-deprecated-volatile -Wno-unused-function \
                   -fno-sanitize=signed-integer-overflow -mgeneral-regs-only

SRCS                 := dagu/DaguBoardInit.cpp dagu/DaguBoardCmds.cpp
FLAGS_DaguBoardCmds  := $(BOARD_CMD_FLAGS)

EXPORTS := dagu_board_init_register_all dagu_board_init_run_early \
           dagu_board_init_run_bsd dagu_board_init_run_peripherals \
           dagu_board_init_run_late_gpu \
           dagu_board_cmds_register_all
include $(BUILD_MODULE)
