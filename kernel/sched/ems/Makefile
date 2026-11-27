obj-y += model.o opp.o service.o
obj-$(CONFIG_DEBUG_FS) += debug.o
obj-$(CONFIG_SCHED_DEBUG) += energy.o placement.o native.o
ifeq ($(CONFIG_SCHED_DEBUG)$(CONFIG_SCHED_EHMP),yy)
obj-y += shadow.o
obj-$(CONFIG_TRACING) += migration.o
endif
