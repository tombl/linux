LD = $(LLVM_PREFIX)wasm-ld$(LLVM_SUFFIX)

WASM_FEATURES = -matomics -mbulk-memory -mextended-const -mmultivalue -mmutable-globals -mnontrapping-fptoint -mreference-types -msign-ext -msimd128

cflags-y += -Wno-incompatible-library-redeclaration -D__DISABLE_EXPORTS '-D__builtin_return_address=wasm_kernel_return_address' $(WASM_FEATURES) -mllvm -wasm-enable-sjlj
aflags-y += -D__DISABLE_EXPORTS

KBUILD_CFLAGS += $(cflags-y)
KBUILD_AFLAGS += $(aflags-y)
LDFLAGS_vmlinux += --import-memory --max-memory=4294967296 --shared-memory --export-table

drivers-y += arch/wasm/drivers/
libs-y += arch/wasm/lib/

# modpost only reads ELF. Without modules, all it would write is an empty file.
.vmlinux.export.c:
	$(Q)touch $@

# This is the usual final link, up to the point where objcopy strips the ELF
# sections and symbols that modpost needed.
vmlinux.wasm: vmlinux.o .vmlinux.export.c $(KBUILD_LDS) FORCE
	$(Q)$(MAKE) -f $(srctree)/scripts/Makefile.vmlinux \
		LDFLAGS_vmlinux="$(LDFLAGS_vmlinux)" vmlinux.unstripped
	$(Q)cp vmlinux.unstripped $@

define archhelp
  echo  '* vmlinux.wasm     - WebAssembly kernel image'
endef
