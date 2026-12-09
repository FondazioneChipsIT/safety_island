# Copyright 2023 ETH Zurich and University of Bologna
# Solderpad Hardware License, Version 0.51, see LICENSE for details.
# SPDX-License-Identifier: SHL-0.51

BENDER  ?= bender
PYTHON3 ?= python3
REGGEN  ?= $(PYTHON3) $(shell $(BENDER) path register_interface)/vendor/lowrisc_opentitan/util/regtool.py

VLOG_ARGS += -suppress 2583 -suppress 13314 -svinputport=compat

SAFED_ROOT     ?= $(shell $(BENDER) path safety_island)
SAFED_SW_DIR   ?= $(SAFED_ROOT)/sw
SAFED_HW_DIR   ?= $(SAFED_ROOT)/rtl
SAFED_SIM_DIR  ?= $(SAFED_ROOT)/sim
SAFED_BOOT_DIR ?= $(SAFED_ROOT)/boot

################
# Dependencies #
################

# Ensure Bender dependencies are checked out at the revisions of Bender.lock.
# A newer Bender.lock (e.g. after `bender update`) checks them out again, which
# also regenerates sim/compile.tcl.
$(SAFED_ROOT)/.deps: $(SAFED_ROOT)/Bender.lock
	$(BENDER) checkout
	@touch $@

# Make sure dependencies are more up-to-date than any targets run
include $(SAFED_ROOT)/.deps

######################
# Nonfree components #
######################

NONFREE_REMOTE ?= git@iis-git.ee.ethz.ch:carfield/safety-island-nonfree.git
NONFREE_COMMIT ?= ea06e7dc80eb4d3cf592af41ef1e37789336ee3c

.PHONY: nonfree-init
## Initialize Safety Island CI repository
nonfree-init:
	git clone $(NONFREE_REMOTE) $(SAFED_ROOT)/nonfree
	cd $(SAFED_ROOT)/nonfree && git checkout $(NONFREE_COMMIT)

-include $(SAFED_ROOT)/nonfree/nonfree.mk


#####################
# Generate Hardware #
#####################
REG_HTML_STRING = "<!DOCTYPE html>\n<html>\n<head>\n<link rel="stylesheet" href="reg_html.css">\n</head>\n"

$(SAFED_HW_DIR)/soc_ctrl/safety_soc_ctrl_reg_pkg.sv $(SAFED_HW_DIR)/soc_ctrl/safety_soc_ctrl_reg_top.sv: $(SAFED_HW_DIR)/soc_ctrl/safety_soc_ctrl_regs.hjson
	$(REGGEN) $< -t $(SAFED_HW_DIR)/soc_ctrl -r
	cd $(SAFED_ROOT) && git apply $(SAFED_HW_DIR)/soc_ctrl/boot_addr.patch
	printf $(REG_HTML_STRING) > $(SAFED_HW_DIR)/soc_ctrl/safety_soc_ctrl.html
	$(REGGEN) $< -d >> $(SAFED_HW_DIR)/soc_ctrl/safety_soc_ctrl.html
	printf "</html>\n" >> $(SAFED_HW_DIR)/soc_ctrl/safety_soc_ctrl.html
	$(REGGEN) $< -D > $(SAFED_HW_DIR)/soc_ctrl/safety_soc_ctrl.h
	cp $(shell $(BENDER) path register_interface)/vendor/lowrisc_opentitan/util/reggen/reg_html.css $(SAFED_HW_DIR)/soc_ctrl

$(SAFED_HW_DIR)/safety_island_bootrom.sv:
	$(MAKE) -C$(SAFED_BOOT_DIR) clean safety_island_bootrom.sv
	cp $(SAFED_BOOT_DIR)/safety_island_bootrom.sv $(SAFED_HW_DIR)/safety_island_bootrom.sv

$(SAFED_HW_DIR)/safety_island_bootrom_carfield.sv:
	$(MAKE) -C$(SAFED_BOOT_DIR) clean safety_island_bootrom.sv CARFIELD=1
	cp $(SAFED_BOOT_DIR)/safety_island_bootrom.sv $(SAFED_HW_DIR)/safety_island_bootrom_carfield.sv

# Register frontend of the iDMA (32-bit addresses, 2D transfers, OBI configuration port) and
# its C header, generated from the SystemRDL description of the `idma` dependency by its own
# `idma.mk`. That makefile decides by itself what is out of date, so the files follow the iDMA
# version of Bender.lock. It runs through `uv` by default: the Python of this flow is used
# instead. Needs `bc` and the PeakRDL packages of requirements.txt.
IDMA_GEN_DIR  := $(abspath $(SAFED_HW_DIR))/dma
IDMA_FE_FILES := $(addprefix $(IDMA_GEN_DIR)/idma_reg32_2d_, \
                   addrmap_pkg.sv reg_pkg.sv reg_top.sv top.sv regs_unpacked.h)

.PHONY: safed-idma-gen
## Generate the iDMA register frontend
safed-idma-gen: $(SAFED_ROOT)/.deps
	mkdir -p $(IDMA_GEN_DIR)
	idma=$$($(BENDER) path idma) && $(MAKE) -f $$idma/idma.mk IDMA_ROOT=$$idma \
		IDMA_RTL_DIR=$(IDMA_GEN_DIR) IDMA_SW_DIR=$(IDMA_GEN_DIR) IDMA_REG_CPUIF=obi-flat \
		PYTHON="$(PYTHON3)" PEAKRDL="$(PYTHON3) -m peakrdl" $(IDMA_FE_FILES)

.PHONY: safed-hw-gen safed-bootrom-gen
## Generate Safety Island HW sources
safed-hw-gen: $(SAFED_HW_DIR)/soc_ctrl/safety_soc_ctrl_reg_pkg.sv $(SAFED_HW_DIR)/soc_ctrl/safety_soc_ctrl_reg_top.sv safed-idma-gen
## Generate Safety Island bootrom
safed-bootrom-gen: $(SAFED_HW_DIR)/safety_island_bootrom.sv $(SAFED_HW_DIR)/safety_island_bootrom_carfield.sv

###########
# Scripts #
###########

# Generate Safety Island Questa Simulation Compile script. It lists the sources, so
# it depends on the dependencies and on the manifest of this package.
$(SAFED_SIM_DIR)/compile.tcl: $(SAFED_ROOT)/.deps $(SAFED_ROOT)/Bender.yml
	echo 'set ROOT [file normalize [file dirname [info script]]/..]' > $(SAFED_SIM_DIR)/compile.tcl
	bender script vsim -p safety_island -t test -t rtl -t cv32e40p_use_ff_regfile \
		--vlog-arg="$(VLOG_ARGS)" --vcom-arg="" \
		| grep -v "set ROOT" >> $(SAFED_SIM_DIR)/compile.tcl
	echo 'vlog "$$ROOT/rtl/tb/elfloader.cpp" -ccflags "-std=c++11"' >> $(SAFED_SIM_DIR)/compile.tcl

clean_$(SAFED_SIM_DIR)/compile.tcl:
	rm -rf $(SAFED_SIM_DIR)/compile.tcl

clean: clean_$(SAFED_SIM_DIR)/compile.tcl

##############
# Simulation #
##############

SIM_TOP ?= tb_safety_island_jtag

# On ETH machines Questa is started through a versioned wrapper command.
ifneq (,$(wildcard /etc/iis.version))
QUESTA ?= questa-2022.3
VSIM   ?= $(QUESTA) vsim
VOPT   ?= $(QUESTA) vopt
else
VSIM   ?= vsim
VOPT   ?= vopt
endif

VOPT_FLAGS += +acc

.PHONY: safed_sim_all
safed_sim_all: safed_sim_build safed_sim_opt

.PHONY: safed_sim_build
safed_sim_build:
	cd $(SAFED_SIM_DIR) && $(VSIM) -c -do 'source compile.tcl; quit'

.PHONY: safed_sim_opt
safed_sim_opt:
	cd $(SAFED_SIM_DIR) && $(VOPT) $(VOPT_FLAGS) -o vopt_tb $(SIM_TOP) -work work

.PHONY: safed_sim_clean
safed_sim_clean:
	$(RM) -r $(SAFED_SIM_DIR)/work
	$(RM) $(SAFED_SIM_DIR)/modelsim.ini
	$(RM) $(SAFED_SIM_DIR)/transcript
	$(RM) $(SAFED_SIM_DIR)/vsim.wlf

##############
## SOFTWARE ##
##############

$(SAFED_SW_DIR)/pulp-runtime:
	git clone https://github.com/pulp-platform/pulp-runtime.git -b safety-island $@

$(SAFED_SW_DIR)/pulp-freertos:
	git clone https://github.com/pulp-platform/pulp-freertos.git $@
	cd $@; \
	git checkout carfield/safety-island; \
	git submodule update --init --recursive

.PHONY: safed-sw-all
## Generate Safety Island software dependencies
safed-sw-all: $(SAFED_SW_DIR)/pulp-runtime $(SAFED_SW_DIR)/pulp-freertos
