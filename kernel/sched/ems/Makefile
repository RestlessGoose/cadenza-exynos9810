obj-y += model.o opp.o
obj-$(CONFIG_DEBUG_FS) += debug.o
ifeq ($(CONFIG_SCHED_DEBUG)$(CONFIG_SCHED_EHMP),yy)
obj-y += energy.o placement.o shadow.o
obj-$(CONFIG_TRACING) += migration.o
endif
