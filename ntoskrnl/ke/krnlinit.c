/*
 * PROJECT:         ReactOS Kernel
 * LICENSE:         GPL - See COPYING in the top level directory
 * PURPOSE:         Portable part of kernel initialization
 * PROGRAMMERS:     Alex Ionescu (alex.ionescu@reactos.org)
 */

/*
 * The part of the early startup that is the same on every processor.
 *
 * ke/<arch>/kiinit.c calls KiInitSpinLocks and KiInitSystem in phase 0,
 * before there is memory to allocate or anything to schedule.  Phase 1
 * calls KeInitSystem from ex/init.c, when both work.
 */

#include <ntoskrnl.h>
#define NDEBUG
#include <debug.h>
#include <internal/napi.h>

/* What kind of processor this is, and what it can do (KF_ bits). */
USHORT KeProcessorArchitecture;
USHORT KeProcessorLevel;
USHORT KeProcessorRevision;
ULONG64 KeFeatureBits;

ULONG KiServiceLimit = NUMBER_OF_SYSCALLS;

/* What the boot loader told us.  Freed at the end of phase 1. */
PLOADER_PARAMETER_BLOCK KeLoaderBlock;

PKPRCB KiProcessorBlock[MAXIMUM_PROCESSORS];

/* Memory nodes, for machines that have several.  We use only one. */
KNODE KiNode0;
PKNODE KeNodeBlock[1] = { &KiNode0 };
UCHAR KeNumberNodes = 1;
UCHAR KeProcessNodeSeed;

/* The code that starts the kernel runs in these; later they idle. */
ETHREAD KiInitialThread;
EPROCESS KiInitialProcess;

/*
 * Spin locks of the whole system.  They are here, and not with the code that
 * uses them, because each processor has a queue for every one of them; see
 * KiInitSpinLocks.
 */
KSPIN_LOCK KiDispatcherLock;
KSPIN_LOCK MmPfnLock;
KSPIN_LOCK MmSystemSpaceLock;
KSPIN_LOCK CcBcbSpinLock;
KSPIN_LOCK CcMasterSpinLock;
KSPIN_LOCK CcVacbSpinLock;
KSPIN_LOCK CcWorkQueueSpinLock;
KSPIN_LOCK NonPagedPoolLock;
KSPIN_LOCK MmNonPagedPoolLock;
KSPIN_LOCK IopCancelSpinLock;
KSPIN_LOCK IopVpbSpinLock;
KSPIN_LOCK IopDatabaseLock;
KSPIN_LOCK IopCompletionLock;
KSPIN_LOCK NtfsStructLock;
KSPIN_LOCK AfdWorkQueueSpinLock;
KSPIN_LOCK KiTimerTableLock[LOCK_QUEUE_TIMER_TABLE_LOCKS];
KSPIN_LOCK KiReverseStallIpiLock;

/*
 * Set up the lists and tables that the kernel keeps once for the whole
 * system.  Called on the boot processor only.
 */
CODE_SEG("INIT")
VOID
NTAPI
KiInitSystem(VOID)
{
	ULONG i;

	InitializeListHead(&KeBugcheckCallbackListHead);
	InitializeListHead(&KeBugcheckReasonCallbackListHead);
	KeInitializeSpinLock(&BugCheckCallbackLock);

	KeInitializeDpc(&KiTimerExpireDpc, KiTimerExpiration, NULL);
	KeSetTargetProcessorDpc(&KiTimerExpireDpc, 0);

	KeInitializeSpinLock(&KiProfileLock);
	InitializeListHead(&KiProfileListHead);
	InitializeListHead(&KiProfileSourceListHead);

	/* An empty slot must look as if its next timer were far away. */
	for (i = 0; i < TIMER_TABLE_SIZE; i++) {
		InitializeListHead(&KiTimerTableListHead[i].Entry);
		KiTimerTableListHead[i].Time.HighPart = 0xFFFFFFFF;
		KiTimerTableListHead[i].Time.LowPart = 0;
	}

	KeInitializeEvent(&KiSwapEvent, SynchronizationEvent, FALSE);
	InitializeListHead(&KiProcessInSwapListHead);
	InitializeListHead(&KiProcessOutSwapListHead);
	InitializeListHead(&KiStackInSwapListHead);

	ExInitializeFastMutex(&KiGenericCallDpcMutex);

	/* Table 0 holds the system calls of the kernel. */
	KeServiceDescriptorTable[0].Base = MainSSDT;
	KeServiceDescriptorTable[0].Count = NULL;
	KeServiceDescriptorTable[0].Limit = KiServiceLimit;
	KeServiceDescriptorTable[1].Limit = 0;
	KeServiceDescriptorTable[0].Number = MainSSPT;

	/* win32k adds its calls to this copy, for threads with windows. */
	RtlCopyMemory(KeServiceDescriptorTableShadow, KeServiceDescriptorTable,
	    sizeof(KeServiceDescriptorTable));
}

/*
 * Set up the scheduler, DPC and lock fields of one processor.  The boot
 * processor also initializes the locks themselves.
 */
CODE_SEG("INIT")
VOID
NTAPI
KiInitSpinLocks(IN PKPRCB Prcb, IN CCHAR Number)
{
	ULONG i;

	Prcb->QueueIndex = 1;
	Prcb->ReadySummary = 0;
	Prcb->DeferredReadyListHead.Next = NULL;
	for (i = 0; i < MAXIMUM_PRIORITY; i++)
		InitializeListHead(&Prcb->DispatcherReadyListHead[i]);

	InitializeListHead(&Prcb->DpcData[DPC_NORMAL].DpcListHead);
	KeInitializeSpinLock(&Prcb->DpcData[DPC_NORMAL].DpcLock);
	Prcb->DpcData[DPC_NORMAL].DpcQueueDepth = 0;
	Prcb->DpcData[DPC_NORMAL].DpcCount = 0;
	Prcb->DpcRoutineActive = FALSE;
	Prcb->MaximumDpcQueueDepth = KiMaximumDpcQueueDepth;
	Prcb->MinimumDpcRate = KiMinimumDpcRate;
	Prcb->AdjustDpcThreshold = KiAdjustDpcThreshold;
	KeInitializeDpc(&Prcb->CallDpc, NULL, NULL);
	KeSetTargetProcessorDpc(&Prcb->CallDpc, Number);
	KeSetImportanceDpc(&Prcb->CallDpc, HighImportance);

	InitializeListHead(&Prcb->WaitListHead);

	/*
	 * A processor that waits for a queued lock spins on its own entry
	 * here instead of on the lock that all of them share.
	 */
#define INIT_QUEUE(n, lock) do {			\
	Prcb->LockQueue[n].Next = NULL;			\
	Prcb->LockQueue[n].Lock = (lock);		\
} while (0)

	INIT_QUEUE(LockQueueDispatcherLock, &KiDispatcherLock);
	INIT_QUEUE(LockQueueExpansionLock, NULL);
	INIT_QUEUE(LockQueuePfnLock, &MmPfnLock);
	INIT_QUEUE(LockQueueSystemSpaceLock, &MmSystemSpaceLock);
	INIT_QUEUE(LockQueueBcbLock, &CcBcbSpinLock);
	INIT_QUEUE(LockQueueMasterLock, &CcMasterSpinLock);
	INIT_QUEUE(LockQueueVacbLock, &CcVacbSpinLock);
	INIT_QUEUE(LockQueueWorkQueueLock, &CcWorkQueueSpinLock);
	INIT_QUEUE(LockQueueNonPagedPoolLock, &NonPagedPoolLock);
	INIT_QUEUE(LockQueueMmNonPagedPoolLock, &MmNonPagedPoolLock);
	INIT_QUEUE(LockQueueIoCancelLock, &IopCancelSpinLock);
	INIT_QUEUE(LockQueueIoVpbLock, &IopVpbSpinLock);
	INIT_QUEUE(LockQueueIoDatabaseLock, &IopDatabaseLock);
	INIT_QUEUE(LockQueueIoCompletionLock, &IopCompletionLock);
	INIT_QUEUE(LockQueueNtfsStructLock, &NtfsStructLock);
	INIT_QUEUE(LockQueueAfdWorkQueueLock, &AfdWorkQueueSpinLock);
	INIT_QUEUE(LockQueueUnusedSpare16, NULL);

	for (i = 0; i < LOCK_QUEUE_TIMER_TABLE_LOCKS; i++) {
		if (Number == 0)
			KeInitializeSpinLock(&KiTimerTableLock[i]);
		INIT_QUEUE(LockQueueTimerTableLock + i, &KiTimerTableLock[i]);
	}
#undef INIT_QUEUE

	KeInitializeSpinLock(&Prcb->PrcbLock);

	if (Number == 0) {
		KeInitializeSpinLock(&KiDispatcherLock);
		KeInitializeSpinLock(&KiReverseStallIpiLock);
		KeInitializeSpinLock(&MmPfnLock);
		KeInitializeSpinLock(&MmSystemSpaceLock);
		KeInitializeSpinLock(&CcBcbSpinLock);
		KeInitializeSpinLock(&CcMasterSpinLock);
		KeInitializeSpinLock(&CcVacbSpinLock);
		KeInitializeSpinLock(&CcWorkQueueSpinLock);
		KeInitializeSpinLock(&IopCancelSpinLock);
		KeInitializeSpinLock(&IopCompletionLock);
		KeInitializeSpinLock(&IopDatabaseLock);
		KeInitializeSpinLock(&IopVpbSpinLock);
		KeInitializeSpinLock(&NonPagedPoolLock);
		KeInitializeSpinLock(&MmNonPagedPoolLock);
		KeInitializeSpinLock(&NtfsStructLock);
		KeInitializeSpinLock(&AfdWorkQueueSpinLock);
	}
}

/*
 * Compute 1 / Divisor as a 64-bit fraction and a shift, so that the clock
 * code can multiply where it would have to divide.
 *
 * This is long division in binary.  It stops when the top bit of the
 * fraction is set, which leaves no precision unused.
 */
CODE_SEG("INIT")
LARGE_INTEGER
NTAPI
KiComputeReciprocal(IN LONG Divisor, OUT PUCHAR Shift)
{
	LARGE_INTEGER r = {{0, 0}};
	LONG bits = 0, rest = 1;

	while (r.HighPart >= 0) {
		bits++;
		r.HighPart = (r.HighPart << 1) | (r.LowPart >> 31);
		r.LowPart <<= 1;

		rest <<= 1;
		if (rest >= Divisor) {
			rest -= Divisor;
			r.LowPart |= 1;
		}
	}

	/* Round up, and carry by hand from the low half to the high half. */
	if (rest != 0) {
		if (r.LowPart == 0xFFFFFFFF &&
		    r.HighPart == (LONG)0xFFFFFFFF) {
			r.LowPart = 0;
			r.HighPart = 0x80000000;
			bits--;
		} else if (r.LowPart == 0xFFFFFFFF) {
			r.LowPart = 0;
			r.HighPart++;
		} else
			r.LowPart++;
	}

	*Shift = (UCHAR)bits - 64;
	return r;
}

/*
 * Phase 1 of the kernel proper: finish what needed a working scheduler.
 */
CODE_SEG("INIT")
BOOLEAN
NTAPI
KeInitSystem(VOID)
{
	if (KeThreadDpcEnable) {
		/* FIXME: TODO */
		DPRINT1("Threaded DPCs not yet supported\n");
	}

	KiInitMachineDependent();
	return TRUE;
}
