#
# Makefile for the Linux kernel device drivers.
#
# 15 Sep 2000, Christoph Hellwig <hch@infradead.org>
# Rewritten to use lists instead of if-statements.
#

ifeq ($(KPERFMON_ENABLED),y)
	obj-y				+= kperfmon.o
else
	obj-y				+= ologk.o
endif
