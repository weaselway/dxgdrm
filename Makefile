# Out-of-tree build against a prepared WSL kernel tree. WSL has no
# /lib/modules/$(uname -r)/build. The flake's dev shell (`nix develop`) sets
# KDIR to such a tree, and KGCC to the compiler its vmlinux was built with:
# CONFIG_MODVERSIONS=y, and the symbol CRCs depend on the compiler.
KDIR ?= $(error KDIR is not set, run make in `nix develop`)

# LOCALVERSION must be set (to empty) or setlocalversion appends a "+" for a
# tree that is not sitting on an annotated tag -- which a shallow clone is not.
# That "+" lands in vermagic and insmod then rejects the module.
KBUILD_ARGS := LOCALVERSION=

ifneq ($(KGCC),)
KBUILD_ARGS += CC=$(KGCC)
endif

obj-m += dxgdrm.o
dxgdrm-y := dxgdrm_drv.o dxgdrm_fence.o dxgdrm_gem.o dxgdrm_host.o \
	    dxgdrm_kms.o dxgdrm_presenter.o

# dxgdrm_host.c uses dxgkrnl's internal structs to take resources the host
# shares with the VM.
CFLAGS_dxgdrm_host.o += -I$(srctree)/drivers/hv/dxgkrnl

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(KBUILD_ARGS) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) $(KBUILD_ARGS) clean

.PHONY: all clean
