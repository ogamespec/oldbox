PYTHON ?= python3
VERILATOR ?= verilator

.DEFAULT_GOAL := rtl-lint

MICROCODE_RTL_STAMP := .build/microcode-rtl/.stamp
MICROCODE_RTL_DEPS  := $(wildcard microcode/src/*.asm microcode/tools/*.py)

# Software model: the Verilated z86 core wrapped by sim/z86_model.cpp and a
# standalone CLI testbench (sim/sim_main.cpp).  Requires Verilator >= 5.04
# (5.032 crashes on this RTL, see rtl/z86_pkg.sv) and Python 3 with mpmath
# for the microcode images.
SIM_MDIR := sim/obj_dir
SIM_DEPS := $(MICROCODE_RTL_STAMP) $(wildcard rtl/*.sv rtl/*/*.sv) \
            $(wildcard sim/*.cpp sim/*.hpp)

.PHONY: microcode microcode-rtl microcode-check rtl-lint sim clean

microcode: microcode-rtl

$(MICROCODE_RTL_STAMP): $(MICROCODE_RTL_DEPS)
	$(PYTHON) microcode/tools/build.py --output .build/microcode-rtl
	@echo "open" > $@

microcode-rtl: $(MICROCODE_RTL_STAMP)

microcode-check:
	$(MAKE) -C microcode check

rtl-lint: $(MICROCODE_RTL_STAMP)
	mkdir -p .build/rtl
	$(VERILATOR) --lint-only --timing --assert --top-module z86 -f rtl/files.f
	$(VERILATOR) --lint-only --timing --assert --top-module z86_top -DZ86_L2 -DZ86_HARDWARE -f rtl/files.f
	$(VERILATOR) --lint-only --timing --assert --top-module z86_top -DZ86_L2 -DZ86_HARDWARE -DZ86_PROFILE_LITE -f rtl/files.f

sim: $(SIM_DEPS)
	mkdir -p $(SIM_MDIR)
	$(VERILATOR) --cc --exe --build --timing --assert -O3 -CFLAGS -O3 -CFLAGS -march=native \
	    --top-module z86 -f rtl/files.f \
	    --Mdir $(SIM_MDIR) -o z86sim \
	    "-GLOW_1MB_UC_MASK=16'hffff" \
	    -CFLAGS "-std=c++20 -I$(CURDIR)/$(SIM_MDIR) -I$(CURDIR)/sim" \
	    $(abspath sim/z86_model.cpp) $(abspath sim/sim_main.cpp)
	@echo "sim binary: $(SIM_MDIR)/z86sim"

clean:
	rm -rf .build microcode/.build sim/obj_dir
