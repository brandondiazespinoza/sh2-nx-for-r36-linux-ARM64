# Builds the open-source host `sh2` (Linux ARM64). Thin wrapper over tools/build_host.py.
#   make RECOMP_SO=/path/to/sh2_recomp.so        (omit it to link a non-runnable stub)
#   make ZIG=/path/to/zig SYSROOT=/path/to/aarch64-sysroot
#   make clean
PYTHON ?= python3
RECOMP_SO ?=
ZIG ?=
SYSROOT ?=

ARGS :=
ifneq ($(RECOMP_SO),)
ARGS += --recomp-so "$(RECOMP_SO)"
endif
ifneq ($(ZIG),)
ARGS += --zig "$(ZIG)"
endif
ifneq ($(SYSROOT),)
ARGS += --sysroot "$(SYSROOT)"
endif

.PHONY: all clean
all:
	$(PYTHON) tools/build_host.py $(ARGS)

clean:
	$(PYTHON) -c "import shutil; [shutil.rmtree(d, ignore_errors=True) for d in ('build/obj-host','build/stub')]; import os; os.path.exists('build/sh2') and os.remove('build/sh2')"
