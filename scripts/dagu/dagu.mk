# scripts/dagu/dagu.mk — Top-level GNU Make driver for all UniXNU-dagu kernel modules.
#
# Usage:
#   make -f scripts/dagu/dagu.mk all                     # build all enabled modules (-j supported)
#   make -f scripts/dagu/dagu.mk Touch                   # build Touch (auto-builds missing DEPS)
#   make -f scripts/dagu/dagu.mk list                    # list enabled modules and their archives
#   make -f scripts/dagu/dagu.mk clean-Touch / clean     # clean one module or all dagu build outputs
#
# Compatible with stock macOS GNU Make 3.81.

SHELL := /bin/bash
.DEFAULT_GOAL := all

_MK_DIR := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
DEVICE  ?= $(abspath $(_MK_DIR)/../..)

ifndef TREE
_CAND_TREES := $(wildcard $(DEVICE)/out/dagu/*/dagu/tree)
ifneq ($(words $(_CAND_TREES)),1)
$(error TREE is not set and could not auto-detect a unique out/dagu/*/dagu/tree; pass TREE=/path/to/tree)
endif
TREE := $(abspath $(_CAND_TREES))
endif

PYTHON       ?= python3
DAGU_CC      := $(PYTHON) $(DEVICE)/scripts/dagu/dagu-cc.py
BUILD_MODULE := $(DEVICE)/scripts/dagu/module.mk
OUT_DIR      := $(TREE)/build/dagu
OBJ_ROOT     := $(OUT_DIR)/obj
UTC_EPOCH    := $(shell date -u +%s)
ZERO_AR_DATE ?= 1
export ZERO_AR_DATE
export UNIXNU_DEVICE := $(DEVICE)

# Resolve external kits once (SM8250_KIT, ADRENO_KIT)
SM8250_KIT := $(shell $(DAGU_CC) --device "$(DEVICE)" resolve-kit sm8250)
ADRENO_KIT := $(shell $(DAGU_CC) --device "$(DEVICE)" resolve-kit adreno)

# ---------------------------------------------------------------------------
# Rule templates invoked by scripts/dagu/module.mk
# ---------------------------------------------------------------------------

define _gen_types_probe
$(1): $(2)/types.h
	@echo "  PROBE types.h ($(3))"
	@$(DAGU_CC) --device "$(DEVICE)" probe-types --tree "$(TREE)" --iquote "$(2)" --kinds "$(3)" --out "$$@"
endef

define _gen_cc_rule
_MOD_OBJS += $(3)
$(3): $(2) $(6)
	@echo "  CC    [$(1)] $$(notdir $(2))"
	@$(DAGU_CC) --device "$(DEVICE)" cc $(4) $(5) $(foreach f,$(7),--flag="$(f)") --src "$(2)" --out "$$@" --dep "$(3:.o=.d)" --dep-target "$$@"
endef

define _gen_archive_rule
$(2): $(3)
	@$(DAGU_CC) --device "$(DEVICE)" archive --out "$$@" $(4) \
		$(if $(5),--overlap-with $(foreach p,$(5),$$(ARCHIVE_$(p)))) \
		--objs $(3)
endef

define _gen_custom_rule
$(2): $(4)
	@echo "  BUILD [$(1)]"
	@cd "$(TREE)" && $(3)
endef

define _gen_mod_phonies
.PHONY: $(1) clean-$(1)
$(1): $(2)
clean-$(1):
	@rm -rf "$(3)" "$(2)"
	@echo "  CLEAN $(1)"
endef

define _wire_deps
$(foreach d,$(DEPS_$(1)),$(if $(ARCHIVE_$(d)),,$(error module '$(1)' depends on disabled/unknown module '$(d)')))
$(foreach p,$(OVERLAP_$(1)),$(if $(ARCHIVE_$(p)),,$(error module '$(1)' overlap-check depends on disabled/unknown module '$(p)')))
$(if $(OBJS_$(1)),$(OBJS_$(1)): | $(foreach d,$(DEPS_$(1)),$(ARCHIVE_$(d))))
$(ARCHIVE_$(1)): $(foreach p,$(OVERLAP_$(1)),$(ARCHIVE_$(p))) | $(foreach d,$(DEPS_$(1)),$(ARCHIVE_$(d)))
endef

ALL_MODULES :=

# ---------------------------------------------------------------------------
# Enabled modules — explicit include (comment out any line to disable a module)
# ---------------------------------------------------------------------------
include $(DEVICE)/package/Common/build.mk
include $(DEVICE)/package/_SysHook/build.mk
include $(DEVICE)/package/_Qcom/build.mk
include $(DEVICE)/package/Board/build.mk
include $(DEVICE)/package/Power/build.mk
include $(DEVICE)/package/Performance/build.mk
include $(DEVICE)/package/Buttons/build.mk
include $(DEVICE)/package/UsbDagu/build.mk
include $(DEVICE)/package/Display/build.mk
include $(DEVICE)/package/Backlight/build.mk
include $(DEVICE)/package/KeyStore/build.mk
include $(DEVICE)/package/Touch/build.mk
include $(DEVICE)/package/Sensors/build.mk
include $(DEVICE)/package/Audio/build.mk
include $(DEVICE)/package/Video/build.mk
include $(DEVICE)/package/Bluetooth/build.mk
include $(DEVICE)/package/Wifi/build.mk
include $(DEVICE)/package/Adreno650/build.mk
# Single 47 GiB APFS container (Wave 2): UfsDisk replaces the legacy three-container NativeUfs
# driver. The old driver is archived at package/_NO_USE/NativeUfs/ (not built), so switching back is:
# git mv it to package/NativeUfs/, uncomment the include below, comment UfsDisk, and restore the
# two archive configs in configs/dagu_defconfig that name the same archive.
# include $(DEVICE)/package/NativeUfs/build.mk
include $(DEVICE)/package/UfsDisk/build.mk

# Wire cross-module DEPS after all build.mk files are registered (order-independent)
$(foreach m,$(ALL_MODULES),$(eval $(call _wire_deps,$(m))))

# ---------------------------------------------------------------------------
# Top-level phony targets
# ---------------------------------------------------------------------------
.PHONY: all list clean patches

patches:
	@$(DAGU_CC) --device "$(DEVICE)" apply-patches --tree "$(TREE)"

all: patches $(foreach m,$(ALL_MODULES),$(ARCHIVE_$(m)))
	@echo "dagu.mk: $(words $(ALL_MODULES)) module(s) ok"

list:
	@$(foreach m,$(ALL_MODULES),printf "%-16s -> %-48s deps=[%s]\n" "$(m)" "$(patsubst $(TREE)/%,%,$(ARCHIVE_$(m)))" "$(DEPS_$(m))";)

clean:
	@rm -rf "$(OUT_DIR)"
	@echo "  CLEAN $(OUT_DIR)"
