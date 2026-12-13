# SPDX-License-Identifier: GPL-2.0
# Apply the 4.9 header fix in memory, leaving the pinned submodule untouched.
# Kbuild normally derives KSU_SRC from the last included makefile.
override KSU_SRC := $(realpath $(kbuild-dir))
ksu_build := $(file <$(KSU_SRC)/Kbuild)
ksu_compat := $(file <$(KSU_SRC)/tools/kernel_compat.mk)
ksu_include := include $$(KSU_SRC)/tools/kernel_compat.mk
ksu_optional := $$(srctree)/include/linux/seccomp_types.h

ifeq ($(findstring $(ksu_include),$(ksu_build)),)
$(error Cannot locate KernelSU compatibility include; check submodule and GNU make >= 4.2)
endif
ifeq ($(findstring $(ksu_optional),$(ksu_compat)),)
$(error KernelSU seccomp probe changed; review the 4.9 header fix)
endif

ksu_compat := $(subst $(ksu_optional),$$(wildcard $(ksu_optional)),$(ksu_compat))
$(eval $(subst $(ksu_include),$(ksu_compat),$(ksu_build)))
