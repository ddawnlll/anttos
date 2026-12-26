/*
 * PROJECT:         ReactOS Kernel
 * LICENSE:         GPL - See COPYING in the top level directory
 * PURPOSE:         Kernel Initialization for x86 CPUs
 * PROGRAMMERS:     Alex Ionescu (alex.ionescu@reactos.org)
 */

/*
 * The first kernel code to run on i386.
 *
 * The boot loader turns paging on and jumps to KiSystemStartup with a block
 * of parameters.  From there:
 *
 *	KiSystemStartup			descriptor tables, traps, debugger
 *	KiSystemStartupBootStack	the same work on the kernel's own stack
 *	init_kernel			this processor, the idle thread
 *	ExpInitializeExecutive		everything else, in ex/init.c
 *
 * When they are done, the thread that ran them becomes the idle thread.
 * KiInitMachineDependent runs much later, from phase 1, when interrupts and
 * the scheduler work.
 */

#include <ntoskrnl.h>
#define NDEBUG
#include <debug.h>
#include "internal/i386/trap_x.h"

static VOID park_processor(PLOADER_PARAMETER_BLOCK);
static VOID get_boot_tables(PKGDTENTRY *, PKIDTENTRY *, PKIPCR *,
    PKTSS *);
static VOID load_idt(PKIDTENTRY);
static VOID verify_cpu(PKPRCB);
static VOID make_page_read_only(PVOID);
static VOID init_kernel(PKPROCESS, PKTHREAD, PVOID, PKPRCB, CCHAR,
    PLOADER_PARAMETER_BLOCK);
static VOID set_nx_policy(PCHAR);
static VOID publish_cpu_features(VOID);
static ULONG measure_cpu_mhz(VOID);
static VOID set_mxcsr_mask(VOID);

/*
 * The boot processor starts on P0BootStack.  Double faults, NMIs and early
 * DPCs use the other stack.  Both names point at the top end.
 */
UCHAR DECLSPEC_ALIGN(PAGE_SIZE) P0BootStackData[KERNEL_STACK_SIZE] = {0};
UCHAR DECLSPEC_ALIGN(PAGE_SIZE) KiDoubleFaultStackData[KERNEL_STACK_SIZE] = {0};
ULONG_PTR P0BootStack = (ULONG_PTR)&P0BootStackData[KERNEL_STACK_SIZE];
ULONG_PTR KiDoubleFaultStack =
    (ULONG_PTR)&KiDoubleFaultStackData[KERNEL_STACK_SIZE];

KSPIN_LOCK KiFreezeExecutionLock;
KSPIN_LOCK Ki486CompatibilityLock;

/* How long the boot took; Ki386PerfEnd prints it. */
ULONG ProcessCount;
ULONGLONG BootCycles, BootCyclesEnd;

/*
 * Entry point of the kernel.  Set up what the processor needs to take traps,
 * start the debugger, then continue on the kernel's own stack.
 */
CODE_SEG("INIT")
DECLSPEC_NORETURN
VOID
NTAPI
KiSystemStartup(IN PLOADER_PARAMETER_BLOCK LoaderBlock)
{
	PKTHREAD thread;
	PKGDTENTRY gdt;
	PKIDTENTRY idt;
	PKTSS tss;
	PKIPCR pcr;
	KIRQL irql;
	ULONG stack, cpu;

	BootCycles = __rdtsc();

	KeLoaderBlock = LoaderBlock;
	cpu = KeNumberProcessors;
	if (cpu == 0) {
		Ke386SetFs(KGDT_R0_PCR);
		__writefsdword(KPCR_PROCESSOR_NUMBER, cpu);

		/* Whoever starts another processor fills these in for it. */
		LoaderBlock->KernelStack = (ULONG_PTR)P0BootStack;
		LoaderBlock->Thread = (ULONG_PTR)&KiInitialThread;
	}
	stack = LoaderBlock->KernelStack;
	thread = (PKTHREAD)LoaderBlock->Thread;
	InitializeListHead(&thread->ApcState.ApcListHead[KernelMode]);

	KiInitializeMachineType();

	if (cpu != 0)
		park_processor(LoaderBlock);

	/* Only the boot processor gets here. */
	get_boot_tables(&gdt, &idt, &pcr, &tss);
	Ki386InitializeTss(tss, idt, gdt);

	RtlZeroMemory(pcr, PAGE_SIZE);
	KiInitializePcr(cpu, pcr, idt, gdt, tss, thread,
	    (PVOID)KiDoubleFaultStack);
	thread->ApcState.Process = &KiInitialProcess.Pcb;

	/* Forget breakpoints that the boot loader may have set. */
	__writefsdword(KPCR_TEB, 0);
	__writefsdword(KPCR_DR6, 0);
	__writefsdword(KPCR_DR7, 0);

	KeInitExceptions();

	/* The kernel runs with the user's data segments. */
	Ke386SetDs(KGDT_R3_DATA | RPL_MASK);
	Ke386SetEs(KGDT_R3_DATA | RPL_MASK);

	load_idt(idt);

	/* Take the freeze lock; nothing can run beside us until it is free. */
	do {
		while (*(volatile PKSPIN_LOCK *)&KiFreezeExecutionLock ==
		    (PVOID)1)
			;
	} while (InterlockedBitTestAndSet((PLONG)&KiFreezeExecutionLock, 0));

	__writefsdword(KPCR_NUMBER, cpu);
	__writefsdword(KPCR_SET_MEMBER, 1 << cpu);
	__writefsdword(KPCR_SET_MEMBER_COPY, 1 << cpu);
	__writefsdword(KPCR_PRCB_SET_MEMBER, 1 << cpu);

	verify_cpu(pcr->Prcb);
	HalInitializeProcessor(cpu, KeLoaderBlock);

	KeActiveProcessors |= __readfsdword(KPCR_SET_MEMBER);
	KeNumberProcessors++;

	KdInitSystem(0, KeLoaderBlock);
	if (KdPollBreakIn())
		DbgBreakPointWithStatus(DBG_STATUS_CONTROL_C);

	/* A stack that overflows should fault, not overwrite its neighbour. */
	make_page_read_only(P0BootStackData);
	make_page_read_only(KiDoubleFaultStackData);

	KeRaiseIrql(HIGH_LEVEL, &irql);
	KiSwitchToBootStack(stack & ~3);
}

/*
 * Second half of KiSystemStartup, on the kernel's own stack.  It must be a
 * function of its own because KiSwitchToBootStack jumps to it by name.
 */
CODE_SEG("INIT")
DECLSPEC_NORETURN
VOID
NTAPI
KiSystemStartupBootStack(VOID)
{
	PKTHREAD thread;

	init_kernel(&KiInitialProcess.Pcb, (PKTHREAD)KeLoaderBlock->Thread,
	    (PVOID)(KeLoaderBlock->KernelStack & ~3),
	    (PKPRCB)__readfsdword(KPCR_PRCB), KeNumberProcessors - 1,
	    KeLoaderBlock);

	/* From here on we are the idle thread. */
	thread = KeGetCurrentThread();
	thread->Priority = 0;
	_enable();
	KeLowerIrql(DISPATCH_LEVEL);
	thread->WaitIrql = DISPATCH_LEVEL;
	KiIdleLoop();
}

/*
 * Set up the scheduler's view of this processor, turn the running code into
 * its idle thread, and start the executive.
 */
CODE_SEG("INIT")
static VOID
init_kernel(PKPROCESS process, PKTHREAD thread, PVOID stack, PKPRCB prcb,
    CCHAR cpu, PLOADER_PARAMETER_BLOCK loader)
{
	ULONG pagedir[2];
	PVOID dpcstack;
	KIRQL irql;

	PoInitializePrcb(prcb);

	if (cpu == 0)
		KeFeatureBits = prcb->FeatureBits |
		    (ULONG64)prcb->FeatureBitsHigh << 32;
	set_nx_policy(KeLoaderBlock->LoadOptions);

	KiSaveProcessorControlState(&prcb->ProcessorState);
#if DBG
	if (cpu == 0)
		KiReportCpuFeatures();
#endif
	KiGetCacheInformation();
	KiInitSpinLocks(prcb, cpu);

	prcb->ParentNode = KeNodeBlock[0];
	prcb->ParentNode->ProcessorMask |= prcb->SetMember;

	if (cpu == 0) {
		KeI386CpuType = prcb->CpuType;
		KeI386CpuStep = prcb->CpuStep;
		KeProcessorArchitecture = PROCESSOR_ARCHITECTURE_INTEL;
		KeProcessorLevel = (USHORT)prcb->CpuType;
		if (prcb->CpuID)
			KeProcessorRevision = prcb->CpuStep;
		KeI386FxsrPresent = (KeFeatureBits & KF_FXSR) != 0;
		KeI386XMMIPresent = (KeFeatureBits & KF_XMMI) != 0;

		prcb->MultiThreadSetMaster = prcb;

		KeLowerIrql(APC_LEVEL);

		KeInitializeSpinLock(&KiFreezeExecutionLock);
		KeInitializeSpinLock(&Ki486CompatibilityLock);

		KiInitSystem();

		/* The memory manager fills in the page tables later. */
		InitializeListHead(&KiProcessListHead);
		pagedir[0] = 0;
		pagedir[1] = 0;
		KeInitializeProcess(process, 0, MAXULONG_PTR, pagedir, FALSE);
		process->QuantumReset = MAXCHAR;
	} else {
		/* FIXME */
		DPRINT1("Starting CPU#%u - you are brave\n", cpu);
	}

	KeInitializeThread(process, thread, NULL, NULL, NULL, NULL, NULL,
	    stack);
	thread->NextProcessor = cpu;
	thread->Priority = HIGH_PRIORITY;
	thread->State = Running;
	thread->Affinity = 1 << cpu;
	thread->WaitIrql = DISPATCH_LEVEL;
	process->ActiveProcessors |= 1 << cpu;

	/* HACK for MmUpdatePageDir */
	((PETHREAD)thread)->ThreadsProcess = (PEPROCESS)process;

	publish_cpu_features();

	prcb->CurrentThread = thread;
	prcb->NextThread = NULL;
	prcb->IdleThread = thread;
	prcb->StartCycles = __rdtsc();

	ExpInitializeExecutive(cpu, loader);

	if (cpu == 0) {
		KiTimeIncrementReciprocal = KiComputeReciprocal(
		    KeMaximumIncrement, &KiTimeIncrementShiftCount);

		/* The executive may have read new limits from the registry. */
		prcb->MaximumDpcQueueDepth = KiMaximumDpcQueueDepth;
		prcb->MinimumDpcRate = KiMinimumDpcRate;
		prcb->AdjustDpcThreshold = KiAdjustDpcThreshold;

		dpcstack = MmCreateKernelStack(FALSE, 0);
		if (dpcstack == NULL)
			KeBugCheckEx(NO_PAGES_AVAILABLE, 1, 0, 0, 0);
		prcb->DpcStack = dpcstack;

		/* 16-bit programs need this to have their own I/O ports. */
		Ki386IopmSaveArea = ExAllocatePoolWithTag(PagedPool, IOPM_SIZE,
		    TAG_KERNEL);
		if (Ki386IopmSaveArea == NULL)
			KeBugCheckEx(NO_PAGES_AVAILABLE, 2, IOPM_SIZE, 0, 0);
	}

	/* An idle priority of 0 lets the phase 1 thread take over. */
	KeRaiseIrql(DISPATCH_LEVEL, &irql);
	KeSetPriorityThread(thread, 0);

	KiAcquirePrcbLock(prcb);
	if (prcb->NextThread == NULL)
		KiIdleSummary |= 1 << cpu;
	KiReleasePrcbLock(prcb);

	/* A zero here tells KeStartAllProcessors that we are done. */
	KeRaiseIrql(HIGH_LEVEL, &irql);
	loader->Prcb = 0;
}

/*
 * Finish the setup of every processor.  Phase 1 calls this once interrupts,
 * the clock and the scheduler work, because it sends requests to all
 * processors and sleeps while it measures their speed.
 */
CODE_SEG("INIT")
VOID
NTAPI
KiInitMachineDependent(VOID)
{
	LARGE_IDENTITY_MAP map;
	NTSTATUS status;
	ULONG count, len, left, affinity;
	BOOLEAN caching = FALSE;

	if (KeFeatureBits & KF_LARGE_PAGE) {
		if (Ki386CreateIdentityMap(&map, Ki386EnableCurrentLargePage,
		    2))
			KeIpiGenericCall(Ki386EnableTargetLargePage,
			    (ULONG_PTR)&map);
		Ki386FreeIdentityMap(&map);
	}

	if (KeFeatureBits & KF_GLOBAL_PAGE) {
		count = KeNumberProcessors;
		KeIpiGenericCall(Ki386EnableGlobalPage, (ULONG_PTR)&count);
	}

	/* Leave the memory types alone if the HAL manages them itself. */
	if (KeFeatureBits & (KF_PAT | KF_MTRR)) {
		status = HalQuerySystemInformation(
		    HalFrameBufferCachingInformation, sizeof(BOOLEAN),
		    &caching, &len);
		if (NT_SUCCESS(status) && caching)
			KeFeatureBits &= ~(KF_PAT | KF_MTRR);
	}
	if (KeFeatureBits & KF_PAT)
		KiInitializePAT();

	if (KeFeatureBits & KF_CR4) {
		count = KeNumberProcessors;
		KeIpiGenericCall(Ki386EnableDE, (ULONG_PTR)&count);
	}

	if (KeFeatureBits & KF_FXSR) {
		count = KeNumberProcessors;
		KeIpiGenericCall(Ki386EnableFxsr, (ULONG_PTR)&count);

		if (KeFeatureBits & KF_XMMI) {
			count = KeNumberProcessors;
			KeIpiGenericCall(Ki386EnableXMMIExceptions,
			    (ULONG_PTR)&count);

			/* FIXME: Implement XMM page zeroing for Mm. */

			/*
			 * The routine starts with a return.  Overwrite it
			 * with a NOP, so that the prefetch below it runs.
			 */
			*(PCHAR)RtlPrefetchMemoryNonTemporal = 0x90;
		}
	}

	/* Turn SYSENTER on, if there is one. */
	KiRestoreFastSyscallReturnState();

	/* The rest has to run on each processor in turn. */
	left = KeActiveProcessors;
	for (affinity = 1; left != 0; affinity <<= 1) {
		if (!(left & affinity))
			continue;
		left &= ~affinity;
		KeSetSystemAffinityThread(affinity);

		KeGetCurrentPrcb()->MHz = 0;
		if (KeFeatureBits & KF_RDTSC)
			KeGetCurrentPrcb()->MHz = measure_cpu_mhz();

		if (KeFeatureBits & KF_MTRR)
			KiInitializeMTRR(left == 0);
		if (KeFeatureBits & KF_AMDK6MTRR)
			KiAmdK6InitializeMTRR();
		if (KiI386PentiumLockErrataPresent)
			KiI386PentiumLockErrataFixup();
		if (KeFeatureBits & KF_FXSR)
			set_mxcsr_mask();
	}
	KeRevertToUserAffinityThread();

	if (KiTimeLimitIsrMicroseconds) {
		/* FIXME: TODO */
		DPRINT1("ISR Time Limit not yet supported\n");
	}

	KiSetCR0Bits();
}

/*
 * Fill in the processor control region, the block at fs:0 through which the
 * kernel finds the current processor and thread.
 */
CODE_SEG("INIT")
VOID
NTAPI
KiInitializePcr(IN ULONG ProcessorNumber,
    IN PKIPCR Pcr,
    IN PKIDTENTRY Idt,
    IN PKGDTENTRY Gdt,
    IN PKTSS Tss,
    IN PKTHREAD IdleThread,
    IN PVOID DpcStack)
{
	Pcr->NtTib.ExceptionList = EXCEPTION_CHAIN_END;
	Pcr->NtTib.StackBase = 0;
	Pcr->NtTib.StackLimit = 0;
	Pcr->NtTib.Self = NULL;

	Pcr->PrcbData.CurrentThread = IdleThread;

	Pcr->SelfPcr = (PKPCR)Pcr;
	Pcr->Prcb = &Pcr->PrcbData;

	Pcr->MajorVersion = PCR_MAJOR_VERSION;
	Pcr->MinorVersion = PCR_MINOR_VERSION;
	Pcr->PrcbData.MajorVersion = PRCB_MAJOR_VERSION;
	Pcr->PrcbData.MinorVersion = PRCB_MINOR_VERSION;

	Pcr->PrcbData.BuildType = 0;
#ifndef CONFIG_SMP
	Pcr->PrcbData.BuildType |= PRCB_BUILD_UNIPROCESSOR;
#endif
#if DBG
	Pcr->PrcbData.BuildType |= PRCB_BUILD_DEBUG;
#endif

	Pcr->PrcbData.Number = (UCHAR)ProcessorNumber;
	Pcr->PrcbData.SetMember = 1 << ProcessorNumber;
	KiProcessorBlock[ProcessorNumber] = Pcr->Prcb;

	Pcr->Irql = PASSIVE_LEVEL;

	Pcr->GDT = (PVOID)Gdt;
	Pcr->IDT = Idt;
	Pcr->TSS = Tss;
	Pcr->TssCopy = Tss;
	Pcr->PrcbData.DpcStack = DpcStack;

	Pcr->PrcbData.MultiThreadProcessorSet = Pcr->PrcbData.SetMember;
}

/*
 * Stop a processor that is not the boot processor.
 * TODO: processors cannot interrupt each other yet, so we use only one.
 */
CODE_SEG("INIT")
static VOID
park_processor(PLOADER_PARAMETER_BLOCK loader)
{
	/* Tell the boot processor that we got this far. */
	KeMemoryBarrier();
	loader->Prcb = 0;

	for (;;)
		YieldProcessor();
}

/*
 * Find the tables that the boot loader made: ask the processor where the
 * GDT and the IDT are, then look up the PCR and the TSS in the GDT.
 */
CODE_SEG("INIT")
static VOID
get_boot_tables(PKGDTENTRY *gdt, PKIDTENTRY *idt, PKIPCR *pcr, PKTSS *tss)
{
	KDESCRIPTOR gdtr, idtr;
	KGDTENTRY entry;
	USHORT tr, fs;

	Ke386GetGlobalDescriptorTable(&gdtr.Limit);
	__sidt(&idtr.Limit);
	*gdt = (PKGDTENTRY)gdtr.Base;
	*idt = (PKIDTENTRY)idtr.Base;

	tr = Ke386GetTr();
	fs = Ke386GetFs();

	entry = *(PKGDTENTRY)((ULONG_PTR)*gdt + (fs & ~RPL_MASK));
	*pcr = (PKIPCR)(ULONG_PTR)(entry.BaseLow |
	    entry.HighWord.Bytes.BaseMid << 16 |
	    entry.HighWord.Bytes.BaseHi << 24);

	entry = *(PKGDTENTRY)((ULONG_PTR)*gdt + (tr & ~RPL_MASK));
	*tss = (PKTSS)(ULONG_PTR)(entry.BaseLow |
	    entry.HighWord.Bytes.BaseMid << 16 |
	    entry.HighWord.Bytes.BaseHi << 24);
}

/*
 * Copy the kernel's trap handlers over the boot loader's.  Entries 2, the
 * NMI, and 8, the double fault, stay as Ki386InitializeTss made them: they
 * switch to a stack of their own.
 */
CODE_SEG("INIT")
static VOID
load_idt(PKIDTENTRY idt)
{
	KIDTENTRY nmi, dblfault;

	RtlCopyMemory(&nmi, &idt[2], sizeof(KIDTENTRY));
	RtlCopyMemory(&dblfault, &idt[8], sizeof(KIDTENTRY));
	RtlCopyMemory(idt, (PVOID)KiIdtDescriptor.Base,
	    KiIdtDescriptor.Limit + 1);
	RtlCopyMemory(&idt[2], &nmi, sizeof(KIDTENTRY));
	RtlCopyMemory(&idt[8], &dblfault, sizeof(KIDTENTRY));
}

/*
 * Refuse to run on a processor that lacks something the kernel relies on.
 * The second bugcheck parameter is 1 if CPUID is missing, 0x386 for a 386,
 * or 2 if a feature is missing; the third is then its bit in CPUID 1 EDX.
 */
CODE_SEG("INIT")
static VOID
verify_cpu(PKPRCB prcb)
{
	CPU_INFO info;
	ULONG64 features;
	ULONG flags, newflags, cr0;

	/* A processor has CPUID if this flag can be changed. */
	flags = __readeflags();
	newflags = flags ^ EFLAGS_ID;
	__writeeflags(newflags);
	newflags = __readeflags();
	if (newflags == flags)
		KeBugCheckEx(UNSUPPORTED_PROCESSOR, 0x1, 0, 0, 0);
	flags |= EFLAGS_ID;
	__writeeflags(flags);

	/* CPUID 0 returns the highest number it takes; we need 1. */
	KiCpuId(&info, 0);
	if (info.Eax == 0)
		KeBugCheckEx(UNSUPPORTED_PROCESSOR, 0x1, 0, 0, 0);

	KiSetProcessorType();
	if (prcb->CpuType == 3)
		KeBugCheckEx(UNSUPPORTED_PROCESSOR, 0x386, 0, 0, 0);

	features = KiGetFeatureBits();
	if (!(features & KF_RDTSC))
		KeBugCheckEx(UNSUPPORTED_PROCESSOR, 0x2, 0x00000010, 0, 0);
	if (!(features & KF_CMPXCHG8B))
		KeBugCheckEx(UNSUPPORTED_PROCESSOR, 0x2, 0x00000100, 0, 0);

	/* FIXME: put the FPU into the feature bits? */
	KiCpuId(&info, 1);
	if (!(info.Edx & 0x00000001))
		KeBugCheckEx(UNSUPPORTED_PROCESSOR, 0x2, 0x00000001, 0, 0);

	/* Use the real FPU and let it report errors as exceptions. */
	cr0 = __readcr0();
	cr0 &= ~(CR0_EM | CR0_MP);
	cr0 |= CR0_NE;
	__writecr0(cr0);

	/* The first Pentiums divide wrongly. */
	if (KiIsNpxErrataPresent())
		KeBugCheckEx(UNSUPPORTED_PROCESSOR, 0x2, 0x00000001, 0, 0);

	prcb->FeatureBits = (ULONG)features;
	prcb->FeatureBitsHigh = features >> 32;
}

/*
 * Take away write access to the page at addr.
 */
static VOID
make_page_read_only(PVOID addr)
{
	PHARDWARE_PTE pte;

	ASSERT(ALIGN_DOWN_POINTER_BY(addr, PAGE_SIZE) == addr);

	pte = (PHARDWARE_PTE)PTE_BASE + (ULONG_PTR)addr / PAGE_SIZE;
	ASSERT(pte->Valid);
	ASSERT(pte->Write);

	pte->Write = 0;
	__invlpg(addr);
}

/*
 * Read from the boot options whether data pages may hold code.
 */
CODE_SEG("INIT")
static VOID
set_nx_policy(PCHAR options)
{
	SharedUserData->NXSupportPolicy = NX_SUPPORT_POLICY_OPTIN;

	/*
	 * XXX "NOEXECUTE" also matches NOEXECUTE=ALWAYSOFF, so that option
	 * turns NX on.  Only a plain EXECUTE reaches the last case.
	 */
	if (strstr(options, "NOEXECUTE=ALWAYSON")) {
		SharedUserData->NXSupportPolicy = NX_SUPPORT_POLICY_ALWAYSON;
		KeFeatureBits |= KF_NX_ENABLED;
	} else if (strstr(options, "NOEXECUTE=OPTOUT")) {
		SharedUserData->NXSupportPolicy = NX_SUPPORT_POLICY_OPTOUT;
		KeFeatureBits |= KF_NX_ENABLED;
	} else if (strstr(options, "NOEXECUTE=OPTIN") ||
	    strstr(options, "NOEXECUTE")) {
		KeFeatureBits |= KF_NX_ENABLED;
	} else if (strstr(options, "NOEXECUTE=ALWAYSOFF") ||
	    strstr(options, "EXECUTE")) {
		SharedUserData->NXSupportPolicy = NX_SUPPORT_POLICY_ALWAYSOFF;
		KeFeatureBits |= KF_NX_DISABLED;
	}
}

/*
 * Tell user programs what the processor can do.  They read it through
 * IsProcessorFeaturePresent.
 */
CODE_SEG("INIT")
static VOID
publish_cpu_features(VOID)
{
#define PUBLISH(pf, cond) \
	SharedUserData->ProcessorFeatures[pf] = (cond) ? TRUE : FALSE

	PUBLISH(PF_FLOATING_POINT_PRECISION_ERRATA, FALSE);
	PUBLISH(PF_MMX_INSTRUCTIONS_AVAILABLE, KeFeatureBits & KF_MMX);
	PUBLISH(PF_COMPARE_EXCHANGE_DOUBLE, KeFeatureBits & KF_CMPXCHG8B);
	PUBLISH(PF_XMMI_INSTRUCTIONS_AVAILABLE,
	    (KeFeatureBits & KF_FXSR) && (KeFeatureBits & KF_XMMI));
	PUBLISH(PF_XMMI64_INSTRUCTIONS_AVAILABLE,
	    (KeFeatureBits & KF_FXSR) && (KeFeatureBits & KF_XMMI64));
	PUBLISH(PF_3DNOW_INSTRUCTIONS_AVAILABLE, KeFeatureBits & KF_3DNOW);
	PUBLISH(PF_RDTSC_INSTRUCTION_AVAILABLE, KeFeatureBits & KF_RDTSC);
	PUBLISH(PF_RDRAND_INSTRUCTION_AVAILABLE, KeFeatureBits & KF_RDRAND);

	/* Note: On x86 we lack support for saving/restoring SSE state */
	PUBLISH(PF_SSE3_INSTRUCTIONS_AVAILABLE, KeFeatureBits & KF_SSE3);
	PUBLISH(PF_SSSE3_INSTRUCTIONS_AVAILABLE, KeFeatureBits & KF_SSSE3);
	PUBLISH(PF_SSE4_1_INSTRUCTIONS_AVAILABLE, KeFeatureBits & KF_SSE4_1);
	PUBLISH(PF_SSE4_2_INSTRUCTIONS_AVAILABLE, KeFeatureBits & KF_SSE4_2);
#undef PUBLISH
}

/*
 * Measure the clock of the current processor: count its cycles during a
 * sleep of 5 ms.  Stop when two results in a row agree to 1 MHz; after ten
 * tries, settle for the average.
 */
CODE_SEG("INIT")
static ULONG
measure_cpu_mhz(VOID)
{
	KI_SAMPLE_MAP samples[10];
	PKI_SAMPLE_MAP s = samples;
	CPU_INFO info;
	ULONG n = 0, total = 0;

	for (;;) {
		/* CPUID keeps the processor from moving RDTSC around. */
		KiCpuId(&info, 0);
		s->PerfStart = KeQueryPerformanceCounter(NULL);
		s->TSCStart = __rdtsc();
		s->PerfFreq.QuadPart = -50000;
		KeDelayExecutionThread(KernelMode, FALSE, &s->PerfFreq);
		KiCpuId(&info, 0);
		s->PerfEnd = KeQueryPerformanceCounter(&s->PerfFreq);
		s->TSCEnd = __rdtsc();

		s->PerfDelta = s->PerfEnd.QuadPart - s->PerfStart.QuadPart;
		s->TSCDelta = s->TSCEnd - s->TSCStart;
		s->MHz = (ULONG)((s->TSCDelta * s->PerfFreq.QuadPart +
		    500000) / (s->PerfDelta * 1000000));

		if (n != 0 && (s->MHz == s[-1].MHz ||
		    s->MHz == s[-1].MHz + 1 || s->MHz == s[-1].MHz - 1))
			return s[-1].MHz;

		s++;
		if (++n == RTL_NUMBER_OF(samples))
			break;
	}

	while (n--)
		total += samples[n].MHz;
	total /= RTL_NUMBER_OF(samples);
	DPRINT1("Sampling CPU frequency failed. Using average of %lu MHz\n",
	    total);
	return total;
}

/*
 * Find out which bits of MXCSR, the SSE control register, may be set.
 * Setting any other bit faults, so all processors have to agree.
 */
CODE_SEG("INIT")
static VOID
set_mxcsr_mask(VOID)
{
	PFX_SAVE_AREA area;
	ULONG mask = 0xFFBF;

	/* A processor that stores no mask of its own has the default one. */
	area = KiGetThreadNpxArea(KeGetCurrentThread());
	area->U.FxArea.MXCsrMask = 0;
	Ke386SaveFpuState(area);
	if (area->U.FxArea.MXCsrMask != 0)
		mask = area->U.FxArea.MXCsrMask;

	if (KiMXCsrMask == 0)
		KiMXCsrMask = mask;
	else if (KiMXCsrMask != mask)
		KeBugCheckEx(MULTIPROCESSOR_CONFIGURATION_NOT_SUPPORTED,
		    KF_FXSR, KiMXCsrMask, mask, 0);
	KiMXCsrMask &= mask;
}
