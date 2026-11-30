obj-y += model.o opp.o service.o band.o
obj-$(CONFIG_DEBUG_FS) += debug.o
obj-y += energy.o placement.o native.o pressure.o
ifeq ($(CONFIG_SCHED_DEBUG),y)
obj-$(CONFIG_TRACING) += migration.o
endif
obj-$(CONFIG_SCHED_EMS_USS_SSE) += class.o
obj-$(CONFIG_SCHED_EMS_PART) += part.o
ifeq ($(CONFIG_CADENZA_POWER_ENVELOPE),y)
obj-$(CONFIG_SCHED_EMS_USS_SSE) += cl1-budget.o
endif
