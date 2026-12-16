# scripts/dagu/module.mk — Per-module rule generator included at the bottom of
# package/<layer>/<Mod>/build.mk (layer in core / soc / drivers).
# Compatible with macOS stock GNU Make 3.81 (no undefine, no !=, no .ONESHELL).

_CUR_MK   := $(lastword $(filter-out %/module.mk,$(MAKEFILE_LIST)))
_MOD_DIR  := $(patsubst %/,%,$(dir $(_CUR_MK)))
_MOD      := $(notdir $(_MOD_DIR))
_LIB_BASE := lib$(patsubst _%,%,$(_MOD)).a

# Resolve output archive & per-module object staging directory
_ARCHIVE  := $(if $(ARCHIVE),$(ARCHIVE),$(OUT_DIR)/$(_LIB_BASE))
_OBJ_DIR  := $(OBJ_ROOT)/$(_MOD)

ALL_MODULES += $(_MOD)
ARCHIVE_$(_MOD) := $(_ARCHIVE)
DEPS_$(_MOD)    := $(DEPS)
OVERLAP_$(_MOD) := $(OVERLAP_WITH)
MOD_DIR_$(_MOD) := $(_MOD_DIR)

# Resolve relative paths against $(_MOD_DIR) (or package/ for INCS), keeping absolute paths intact
define _resolve_src
$(if $(filter /%,$(1)),$(1),$(_MOD_DIR)/$(1))
endef

# INCS/IQUOTES entries may be written relative to the module dir, to package/ itself
# ("core/Common/mmio"), or to a layer ("Common/mmio", "Qcom/smmu", "Buttons"). Try each in turn so
# a two-level package/ tree resolves the same names the one-level tree used to.
define _resolve_inc
$(if $(filter /%,$(1)),$(1),$(if $(wildcard $(_MOD_DIR)/$(1)),$(_MOD_DIR)/$(1),\
$(if $(wildcard $(DEVICE)/package/$(1)),$(DEVICE)/package/$(1),\
$(firstword $(wildcard $(DEVICE)/package/core/$(1) $(DEVICE)/package/soc/$(1) $(DEVICE)/package/drivers/$(1))))))
endef

# The layer roots are on the search path on purpose: a "core/..."-prefixed include resolves through
# $(DEVICE)/package, while a bare "Common/..."/"Qcom/..."/"Video/..." include resolves through its
# layer root. Both spellings work while the per-TU #include cleanup lands.
_INC_DIRS    := $(DEVICE)/package $(DEVICE)/package/core $(DEVICE)/package/soc $(DEVICE)/package/drivers \
                $(DEVICE)/package/core/Common $(_MOD_DIR) $(foreach d,$(INCS),$(call _resolve_inc,$(d)))
_IQUOTE_DIRS := $(DEVICE)/package/core/Common $(foreach d,$(IQUOTES),$(call _resolve_inc,$(d)))

_COMMON_CC_ARGS := --tree "$(TREE)" \
	$(if $(NO_DEFAULT_FLAGS),--no-default-flags) \
	$(foreach f,$(FLAGS),--flag="$(f)") \
	$(foreach d,$(DEFINES),--define="$(d)") \
	$(foreach q,$(_IQUOTE_DIRS),--iquote "$(q)") \
	$(foreach i,$(_INC_DIRS),--inc "$(i)")

# Optional types.h resolution probe stamp
_TYPES_STAMP :=
ifneq ($(PROBE_TYPES),)
_TYPES_STAMP := $(_OBJ_DIR)/.types-probe.ok
_PROBE_IQ    := $(firstword $(_IQUOTE_DIRS) $(DEVICE)/package/core/Common)
$(eval $(call _gen_types_probe,$(_TYPES_STAMP),$(_PROBE_IQ),$(PROBE_TYPES)))
endif

# Emit per-source compile rules (standard modules) or custom build rule
ifeq ($(CUSTOM_BUILD),)

_MOD_OBJS :=

# 1. Plain sources (0 __mod_init_func slots, 0 static ctors)
$(foreach s,$(SRCS),$(eval $(call _gen_cc_rule,$(_MOD),$(call _resolve_src,$(s)),$(_OBJ_DIR)/$(basename $(notdir $(s))).o,$(_COMMON_CC_ARGS),--allow-slots 0,$(_TYPES_STAMP),$(FLAGS_$(basename $(notdir $(s)))))))

# 2. Early-init class sources (explicitly allowed 1 __mod_init_func slot)
$(foreach s,$(CTOR_SRCS),$(eval $(call _gen_cc_rule,$(_MOD),$(call _resolve_src,$(s)),$(_OBJ_DIR)/$(basename $(notdir $(s))).o,$(_COMMON_CC_ARGS),--allow-slots 1 --initializer __GLOBAL__sub_I_$(notdir $(s)),$(_TYPES_STAMP),$(FLAGS_$(basename $(notdir $(s)))))))

# 3. Staged late sources (objcopy remove __mod_init_func + globalize -> .late.o)
$(foreach s,$(STAGE_SRCS),$(eval $(call _gen_cc_rule,$(_MOD),$(call _resolve_src,$(s)),$(_OBJ_DIR)/$(basename $(notdir $(s))).late.o,$(_COMMON_CC_ARGS),--stage-globalize __GLOBAL__sub_I_$(notdir $(s)) $(if $(STAGE_CHECK_TEXT),--stage-check-text),$(_TYPES_STAMP),$(FLAGS_$(basename $(notdir $(s)))))))

# 4. Stripped sources (objcopy remove __mod_init_func -> 0 slots)
$(foreach s,$(STRIP_SRCS),$(eval $(call _gen_cc_rule,$(_MOD),$(call _resolve_src,$(s)),$(_OBJ_DIR)/$(basename $(notdir $(s))).o,$(_COMMON_CC_ARGS),--strip-mod-init,$(_TYPES_STAMP),$(FLAGS_$(basename $(notdir $(s)))))))

# 5. Unchecked-slot sources (legacy external kit C files with -1 if ever needed)
$(foreach s,$(UNCHECKED_SRCS),$(eval $(call _gen_cc_rule,$(_MOD),$(call _resolve_src,$(s)),$(_OBJ_DIR)/$(basename $(notdir $(s))).o,$(_COMMON_CC_ARGS),--allow-slots -1,$(_TYPES_STAMP),$(FLAGS_$(basename $(notdir $(s)))))))

# 6. Pre-built / custom-generated extra objects (e.g. .set alias .o)
_MOD_OBJS += $(EXTRA_OBJS)
OBJS_$(_MOD) := $(_MOD_OBJS)

# Archive gate flags
_GATE_ARGS := \
	$(if $(EXPECT_SLOTS),--expect-slots $(EXPECT_SLOTS)) \
	$(if $(EXPORTS),--exports $(EXPORTS)) \
	$(if $(FORBID_DEFINED),--forbid-defined $(FORBID_DEFINED)) \
	$(if $(FORBID_IMPORTS),--forbid-imports $(FORBID_IMPORTS)) \
	$(if $(FORBID_IMPORTS_PLAIN),--forbid-imports-plain $(FORBID_IMPORTS_PLAIN)) \
	$(if $(FORBID_PREFIXES),--forbid-prefixes $(FORBID_PREFIXES)) \
	$(if $(FORBID_ALLOW),--forbid-allow $(FORBID_ALLOW)) \
	$(if $(STRINGS),--strings $(STRINGS))

$(eval $(call _gen_archive_rule,$(_MOD),$(_ARCHIVE),$(_MOD_OBJS),$(_GATE_ARGS),$(OVERLAP_WITH)))

# Track clang -MMD header dependencies
-include $(wildcard $(_OBJ_DIR)/*.d)

else
# Custom-script module (Display, Video, Wifi, NativeUfs)
_CUSTOM_SRCS := $(wildcard $(_MOD_DIR)/*.cpp $(_MOD_DIR)/*.c $(_MOD_DIR)/*.h \
	$(_MOD_DIR)/*/*.cpp $(_MOD_DIR)/*/*.c $(_MOD_DIR)/*/*.h \
	$(_MOD_DIR)/*/*/*.cpp $(_MOD_DIR)/*/*/*.c $(_MOD_DIR)/*/*/*.h) $(EXTRA_DEPS)
$(eval $(call _gen_custom_rule,$(_MOD),$(_ARCHIVE),$(CUSTOM_BUILD),$(_CUSTOM_SRCS)))
endif

# Phony shorthand targets: `make <Mod>` and `make clean-<Mod>`
$(eval $(call _gen_mod_phonies,$(_MOD),$(_ARCHIVE),$(_OBJ_DIR)))

# Clear all per-module variables before the next build.mk is included
ARCHIVE              :=
DEPS                 :=
SRCS                 :=
CTOR_SRCS            :=
STAGE_SRCS           :=
STRIP_SRCS           :=
UNCHECKED_SRCS       :=
EXTRA_OBJS           :=
INCS                 :=
IQUOTES              :=
FLAGS                :=
NO_DEFAULT_FLAGS     :=
DEFINES              :=
PROBE_TYPES          :=
STAGE_CHECK_TEXT     :=
EXPECT_SLOTS         :=
EXPORTS              :=
FORBID_DEFINED       :=
FORBID_IMPORTS       :=
FORBID_IMPORTS_PLAIN :=
FORBID_PREFIXES      :=
FORBID_ALLOW         :=
STRINGS              :=
OVERLAP_WITH         :=
CUSTOM_BUILD         :=
EXTRA_DEPS           :=
