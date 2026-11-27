obj-y += model.o opp.o service.o band.o
obj-$(CONFIG_DEBUG_FS) += debug.o
ifeq ($(CONFIG_SCHED_DEBUG),y)
obj-y += energy.o placement.o native.o pressure.o
obj-$(CONFIG_SCHED_EHMP) += shadow.o
obj-$(CONFIG_TRACING) += migration.o
endif
