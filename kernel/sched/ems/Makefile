obj-y += model.o opp.o service.o band.o
obj-$(CONFIG_DEBUG_FS) += debug.o
obj-y += energy.o placement.o native.o pressure.o
ifeq ($(CONFIG_SCHED_DEBUG),y)
obj-$(CONFIG_TRACING) += migration.o
endif
obj-$(CONFIG_SCHED_EMS_USS_SSE) += class.o
obj-$(CONFIG_SCHED_EMS_PART) += part.o
obj-$(CONFIG_SCHED_EMS_CL1_BUDGET) += cl1-budget.o
obj-$(CONFIG_CPU_FREQ_GOV_PRAGMATICA) += pragmatica.o
