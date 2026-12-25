LD = $(LLVM_PREFIX)wasm-ld$(LLVM_SUFFIX)
export WASM_OPT ?= wasm-opt

# The target toolchain provides wasm-ld, but its ld.lld may not link
# native executables. Let HOSTCC choose its linker, including for fixdep.
KBUILD_HOSTLDFLAGS := $(HOST_LFS_LDFLAGS) $(HOSTLDFLAGS)
scripts_basic: KBUILD_HOSTLDFLAGS := $(HOST_LFS_LDFLAGS) $(HOSTLDFLAGS)

WASM_FEATURES = -matomics -mbulk-memory -mextended-const -mmultivalue -mmutable-globals -mnontrapping-fptoint -mreference-types -msign-ext -msimd128

cflags-y += -Wno-incompatible-library-redeclaration -D__DISABLE_EXPORTS '-D__builtin_return_address(level)=((void*)0)' $(WASM_FEATURES) -mllvm -wasm-enable-sjlj
aflags-y += -D__DISABLE_EXPORTS
ldflags-y += --import-memory --max-memory=4294967296 --shared-memory --no-merge-data-segments --export-table

KBUILD_CFLAGS += $(cflags-y)
# With -Oz, Clang 19 keeps calls that it should prove unreachable, and the kernel
# does not link.
cflags-size-$(call clang-min-version, 220000) := -Oz
KBUILD_AFLAGS += $(aflags-y)
KBUILD_LDFLAGS += $(ldflags-y)

drivers-y += arch/wasm/drivers/
libs-y += arch/wasm/lib/

quiet_cmd_wasm2wat = WAT     $@
      cmd_wasm2wat = wasm2wat $< --enable-all -o $@

arch/wasm/vmlinux.wat: vmlinux.o FORCE
	$(call if_changed,wasm2wat)

quiet_cmd_wasm_sections = GEN     $@
      cmd_wasm_sections = $(PERL) arch/wasm/scripts/sections.pl <$< >$@

arch/wasm/sections.json: arch/wasm/vmlinux.wat arch/wasm/scripts/sections.pl FORCE
	$(call if_changed,wasm_sections)

# LLVM addresses a struct member with a separate add, because the kernel's
# -fno-strict-overflow says that the sum may wrap. No valid pointer wraps into
# the first kilobyte of memory, and with --low-memory-unused wasm-opt relies on
# that to move these offsets into the loads and stores.
WASM_OPT_FLAGS = -g -Os --low-memory-unused --optimize-added-constants-propagate \
	--enable-threads --enable-bulk-memory --enable-bulk-memory-opt \
	--enable-extended-const --enable-multivalue --enable-mutable-globals \
	--enable-nontrapping-float-to-int --enable-reference-types \
	--enable-sign-ext --enable-simd

quiet_cmd_wasm_opt = WASMOPT $@
      cmd_wasm_opt = $(WASM_OPT) $(WASM_OPT_FLAGS) -o $@ $<

arch/wasm/vmlinux.opt.o: vmlinux.o FORCE
	$(call if_changed,wasm_opt)

vmlinux-image-y := vmlinux.o
vmlinux-image-$(CONFIG_WASM_OPT) := arch/wasm/vmlinux.opt.o

quiet_cmd_wasm_objcopy = OBJCOPY $@
      cmd_wasm_objcopy = $(OBJCOPY) \
		--add-section=.linux.sections=arch/wasm/sections.json \
		--add-section=.linux.initramfs=usr/initramfs_inc_data \
		$< $@

vmlinux.wasm: $(vmlinux-image-y) arch/wasm/sections.json FORCE
	$(call if_changed,wasm_objcopy)

define archhelp
  echo  '* vmlinux.wasm     - WebAssembly kernel image'
endef
