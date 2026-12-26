/*
 * PROJECT:         ReactOS Kernel
 * LICENSE:         GPL - See COPYING in the top level directory
 * PURPOSE:         Executive Initialization Code
 * PROGRAMMERS:     Alex Ionescu (alex.ionescu@reactos.org)
 *                  Eric Kohl
 */

/*
 * How the kernel starts, from a bare processor to the first user process.
 *
 * Read ExpInitializeExecutive and Phase1InitializationDiscard; they call
 * every part of the kernel in the order in which it comes to life.
 *
 * Phase 0 runs in what later becomes the idle thread.  Nothing can wait
 * yet.  It sets up memory, objects, security and processes, and ends by
 * creating a thread for phase 1.
 *
 * Phase 1 runs in that thread, with interrupts and a scheduler.  It starts
 * the registry, the cache, the drivers, and at last smss, the first user
 * process.  Then the thread stays behind to clear free pages.
 *
 * Whatever fails here stops the system with a bugcheck: there is nobody
 * to return an error to.
 */

#include <ntoskrnl.h>
#include <reactos/buildno.h>
#include "inbv/logo.h"

#define NDEBUG
#include <debug.h>

/* The smallest loader extension we accept is the one of Windows 2003. */
#define EXTENSION_MIN_SIZE \
    RTL_SIZEOF_THROUGH_FIELD(LOADER_PARAMETER_EXTENSION, AcpiTableSize)

/* Buffers of phase 1, too large for the stack. */
typedef struct _INIT_BUFFER {
	WCHAR DebugBuffer[256];
	CHAR VersionBuffer[256];
	CHAR BootlogHeader[256];
	CHAR VersionNumber[24];
	RTL_USER_PROCESS_INFORMATION ProcessInfo;
	WCHAR RegistryBuffer[256];
} INIT_BUFFER, *PINIT_BUFFER;

BOOLEAN NTAPI MmArmInitSystem(IN ULONG, IN PLOADER_PARAMETER_BLOCK);
VOID NTAPI MmFreeLoaderBlock(IN PLOADER_PARAMETER_BLOCK);
NTSTATUS NTAPI RtlpInitializeLocaleTable(VOID);

/* Not static: inlined into Phase1Initialization, it could not be freed. */
VOID NTAPI Phase1InitializationDiscard(IN PVOID);

/* phase 0 */
static BOOLEAN loader_is_valid(PLOADER_PARAMETER_BLOCK);
static VOID read_setup_flags(PLOADER_PARAMETER_BLOCK);
static VOID read_memory_options(PLOADER_PARAMETER_BLOCK, PCHAR);
static VOID burn_memory(PLOADER_PARAMETER_BLOCK, ULONG_PTR, TYPE_OF_MEMORY);
static VOID find_nls_tables(PNLS_DATA_BLOCK);
static VOID use_nls_tables(VOID);
static VOID copy_nls_tables(PLOADER_PARAMETER_BLOCK);
static VOID set_system_root(PCHAR);
static VOID init_executive0(VOID);
static VOID load_boot_symbols(PLOADER_PARAMETER_BLOCK);
static VOID set_version_strings(PVOID);
static ULONG tick_count_multiplier(ULONG);

/* phase 1 */
static VOID show_logo(PLOADER_PARAMETER_BLOCK, PCHAR);
static VOID show_banner(PVOID, PINIT_BUFFER);
static BOOLEAN set_clock(PCHAR, PLARGE_INTEGER);
static VOID start_processors(PCHAR);
static VOID show_machine(PVOID, PINIT_BUFFER);
static BOOLEAN init_executive1(VOID);
static VOID create_root_link(PLOADER_PARAMETER_BLOCK);
static VOID share_nls_tables(VOID);
static VOID update_time_zone(PLARGE_INTEGER, BOOLEAN);
static BOOLEAN read_safe_boot(PVOID, PCHAR);
static VOID write_safe_boot_key(BOOLEAN);
static VOID write_minint_key(VOID);
static VOID start_smss(PINIT_BUFFER, PRTL_USER_PROCESS_PARAMETERS *, PCHAR *);
static VOID set_smss_environment(PRTL_USER_PROCESS_PARAMETERS, SIZE_T);
static VOID smss_failed(PINIT_BUFFER, PCWSTR, NTSTATUS, ULONG);

/* both */
static PCHAR option_value(PCHAR, PCSTR);
static NTSTATUS find_message(PVOID, ULONG, PMESSAGE_RESOURCE_ENTRY *);
static VOID strip_newline(PANSI_STRING);
static NTSTATUS create_directory(PCWSTR, PSECURITY_DESCRIPTOR, PHANDLE);

/* The version we claim to be. */
ULONG NtMajorVersion = VER_PRODUCTMAJORVERSION;
ULONG NtMinorVersion = VER_PRODUCTMINORVERSION;
#if DBG /* Checked Build */
ULONG NtBuildNumber = VER_PRODUCTBUILD | 0xC0000000;
#else   /* Free Build */
ULONG NtBuildNumber = VER_PRODUCTBUILD;
#endif
CHAR NtBuildLab[] = KERNEL_VERSION_BUILD_STR "."
    REACTOS_COMPILER_NAME "_" REACTOS_COMPILER_VERSION;

/* The same as the registry shows it, with the service pack. */
ULONG CmNtSpBuildNumber;
ULONG CmNtCSDVersion;
ULONG CmNtCSDReleaseType;
UNICODE_STRING CmVersionString;
UNICODE_STRING CmCSDVersionString;

ULONG NtGlobalFlag = 0;			/* FLG_ bits, see gflags */
ULONG ExSuiteMask;

/* How far we are, and what kind of start this is. */
ULONG ExpInitializationPhase;
BOOLEAN ExpInTextModeSetup;
BOOLEAN IoRemoteBootClient;
ULONG InitSafeBootMode;
BOOLEAN InitIsWinPEMode, InitWinPEModeType;
BOOLEAN SosEnabled;			/* name each driver as it loads */

/* Where the system is installed, such as C:\ReactOS. */
UNICODE_STRING NtSystemRoot;

/* The first user process.  The registry can name another. */
WCHAR NtInitialUserProcessBuffer[128] = L"\\SystemRoot\\System32\\smss.exe";
ULONG NtInitialUserProcessBufferLength =
    sizeof(NtInitialUserProcessBuffer) - sizeof(WCHAR);
ULONG NtInitialUserProcessBufferType = REG_SZ;

/*
 * National language tables: the ANSI and OEM code pages and the table for
 * upper and lower case, one after the other from ExpNlsTableBase.
 */
PVOID ExpNlsTableBase;
ULONG ExpAnsiCodePageDataOffset, ExpOemCodePageDataOffset;
ULONG ExpUnicodeCaseTableDataOffset;
NLSTABLEINFO ExpNlsTableInfo;
SIZE_T ExpNlsTableSize;
PVOID ExpNlsSectionPointer;

BOOLEAN ExCmosClockIsSane = TRUE;
BOOLEAN ExpRealTimeIsUniversal;

/*
 * Phase 0.  Each processor comes through here, but all except the first
 * only have to introduce themselves to the HAL.
 */
CODE_SEG("INIT")
VOID
NTAPI
ExpInitializeExecutive(IN ULONG Cpu, IN PLOADER_PARAMETER_BLOCK LoaderBlock)
{
	PLDR_DATA_TABLE_ENTRY kernel;
	PCHAR options;

	if (!loader_is_valid(LoaderBlock))
		KeBugCheckEx(MISMATCHED_HAL, 3, LoaderBlock->Extension->Size,
		    LoaderBlock->Extension->MajorVersion,
		    LoaderBlock->Extension->MinorVersion);

	ExInitPoolLookasidePointers();

	if (Cpu != 0) {
		if (!HalInitSystem(ExpInitializationPhase, LoaderBlock))
			KeBugCheck(HAL_INITIALIZATION_FAILED);
		return;
	}

	read_setup_flags(LoaderBlock);
	ExpInitializationPhase = 0;

	options = LoaderBlock->LoadOptions;
	if (options != NULL) {
		_strupr(options);
		read_memory_options(LoaderBlock, options);
	}

	/* From here on, strings can change between ANSI and Unicode. */
	find_nls_tables(LoaderBlock->NlsData);

	if (!HalInitSystem(ExpInitializationPhase, LoaderBlock))
		KeBugCheck(HAL_INITIALIZATION_FAILED);
	_enable();

	SharedUserData->CryptoExponent = 0;
#if DBG
	NtGlobalFlag |= FLG_ENABLE_CLOSE_EXCEPTIONS |
	    FLG_ENABLE_KDEBUG_SYMBOL_LOAD;
#endif

	set_system_root(LoaderBlock->NtBootPathName);
	KiInitializeBugCheck();

	/* The loader read the SYSTEM hive for us; take our settings from it. */
	CmGetSystemControlValues(LoaderBlock->RegistryBase, CmControlVector);
	CmNtSpBuildNumber = VER_PRODUCTBUILD_QFE;
	if ((CmNtCSDVersion & 0xFFFF0000) == 0 && CmNtCSDReleaseType == 1)
		CmNtCSDVersion |= VER_PRODUCTBUILD_QFE << 16;
	NtGlobalFlag |= CmNtGlobalFlag;

	/* Memory: after this there are pools to allocate from. */
	init_executive0();
	if (!MmArmInitSystem(0, LoaderBlock))
		KeBugCheck(PHASE0_INITIALIZATION_FAILED);

	load_boot_symbols(LoaderBlock);
	if (KdBreakAfterSymbolLoad)
		DbgBreakPointWithStatus(DBG_STATUS_CONTROL_C);

	/* An NT 5.2 loader has a shorter extension, without the terminal. */
	if (LoaderBlock->Extension->Size >= sizeof(LOADER_PARAMETER_EXTENSION))
		HeadlessInit(LoaderBlock);

#ifdef _M_AMD64
	SharedUserData->Reserved1 = MM_HIGHEST_USER_ADDRESS_WOW64;
	SharedUserData->Reserved3 = MM_SYSTEM_RANGE_START_WOW64;
#else
	SharedUserData->Reserved1 = (ULONG_PTR)MmHighestUserAddress;
	SharedUserData->Reserved3 = (ULONG_PTR)MmSystemRangeStart;
#endif

	copy_nls_tables(LoaderBlock);

	/* The kernel is the first image in the loader's list. */
	kernel = CONTAINING_RECORD(LoaderBlock->LoadOrderListHead.Flink,
	    LDR_DATA_TABLE_ENTRY, InLoadOrderLinks);
	set_version_strings(kernel->DllBase);

	if (NtGlobalFlag & FLG_KERNEL_STACK_TRACE_DB) {
		/* FIXME: TODO */
		DPRINT1("Kernel-mode stack trace support not yet present."
		    "FLG_KERNEL_STACK_TRACE_DB flag ignored.\n");
	}
	if (NtGlobalFlag & FLG_ENABLE_EXCEPTION_LOGGING) {
		/* FIXME: TODO */
		DPRINT1("Kernel-mode exception logging support not yet present."
		    "FLG_ENABLE_EXCEPTION_LOGGING flag ignored.\n");
	}

	ExpInitializeHandleTables();

#if DBG
	/* Checked builds count how often each system call is used. */
	KeServiceDescriptorTable[0].Count = ExAllocatePoolWithTag(NonPagedPool,
	    KiServiceLimit * sizeof(ULONG), 'llaC');
	KeServiceDescriptorTableShadow[0].Count =
	    KeServiceDescriptorTable[0].Count;
	if (KeServiceDescriptorTable[0].Count != NULL)
		RtlZeroMemory(KeServiceDescriptorTable[0].Count,
		    KiServiceLimit * sizeof(ULONG));
#endif

	/* Objects first: all that follows is made of them. */
	if (!ObInitSystem())
		KeBugCheck(OBJECT_INITIALIZATION_FAILED);
	if (!SeInitSystem())
		KeBugCheck(SECURITY_INITIALIZATION_FAILED);

	/* This also creates the thread for phase 1. */
	if (!PsInitSystem(LoaderBlock))
		KeBugCheck(PROCESS_INITIALIZATION_FAILED);
	if (!PpInitSystem())
		KeBugCheck(PP0_INITIALIZATION_FAILED);
	DbgkInitialize();

	/* What user programs read without a system call. */
	ExpTickCountMultiplier = tick_count_multiplier(KeMaximumIncrement);
	SharedUserData->TickCountMultiplier = ExpTickCountMultiplier;
	SharedUserData->NtMajorVersion = NtMajorVersion;
	SharedUserData->NtMinorVersion = NtMinorVersion;
	SharedUserData->ImageNumberLow = IMAGE_FILE_MACHINE_NATIVE;
	SharedUserData->ImageNumberHigh = IMAGE_FILE_MACHINE_NATIVE;

	/* ReactOS magic */
	*(PULONG)(KI_USER_SHARED_DATA + PAGE_SIZE - sizeof(ULONG)) = 0x8eac705;
}

/*
 * The thread of phase 1.  All startup code is thrown away afterwards, so
 * this function, which stays, does nothing but call the one that goes.
 */
VOID
NTAPI
Phase1Initialization(IN PVOID Context)
{
	Phase1InitializationDiscard(Context);
	MmZeroPageThread();
}

/*
 * Phase 1.  The numbers given to InbvUpdateProgressBar are percent.
 */
CODE_SEG("INIT")
VOID
NTAPI
Phase1InitializationDiscard(IN PVOID Context)
{
	PLOADER_PARAMETER_BLOCK loader = Context;
	PLDR_DATA_TABLE_ENTRY entry;
	PRTL_USER_PROCESS_PARAMETERS params = NULL;
	PRTL_USER_PROCESS_INFORMATION smss;
	PMESSAGE_RESOURCE_ENTRY msg;
	PINIT_BUFFER buf;
	PVOID kernel;
	PCHAR options, env;
	LARGE_INTEGER boottime, timeout;
	SIZE_T size;
	NTSTATUS status;
	BOOLEAN resetbias, altshell = FALSE;

	buf = ExAllocatePoolWithTag(NonPagedPool, sizeof(INIT_BUFFER),
	    TAG_INIT);
	if (buf == NULL)
		KeBugCheckEx(PHASE1_INITIALIZATION_FAILED, STATUS_NO_MEMORY, 8,
		    0, 0);

	ExpInitializationPhase = 1;
	KeSetPriorityThread(KeGetCurrentThread(), HIGH_PRIORITY);
	if (!HalInitSystem(1, loader))
		KeBugCheck(HAL1_INITIALIZATION_FAILED);

	options = loader->LoadOptions ? _strupr(loader->LoadOptions) : NULL;
	show_logo(loader, options);

	/* A system that runs from a CD, without being installed. */
	if (options != NULL && strstr(options, "MININT") != NULL) {
		InitIsWinPEMode = TRUE;
		InitWinPEModeType |= strstr(options, "INRAM") != NULL ?
		    0x80000000 : 0x00000001;
	}

	entry = CONTAINING_RECORD(loader->LoadOrderListHead.Flink,
	    LDR_DATA_TABLE_ENTRY, InLoadOrderLinks);
	kernel = entry->DllBase;
	show_banner(kernel, buf);

	if (!PoInitSystem(0))
		KeBugCheck(INTERNAL_POWER_ERROR);
	resetbias = set_clock(options, &boottime);

	start_processors(options);
	if (!HalAllProcessorsStarted())
		KeBugCheck(HAL1_INITIALIZATION_FAILED);
	show_machine(kernel, buf);
	InbvUpdateProgressBar(5);

	/* Finish what phase 0 began, now that there are threads. */
	if (!ObInitSystem())
		KeBugCheck(OBJECT1_INITIALIZATION_FAILED);
	if (!init_executive1())
		KeBugCheckEx(PHASE1_INITIALIZATION_FAILED, 0, 0, 1, 0);
	if (!KeInitSystem())
		KeBugCheckEx(PHASE1_INITIALIZATION_FAILED, 0, 0, 2, 0);
	if (!KdInitSystem(ExpInitializationPhase, KeLoaderBlock))
		KeBugCheckEx(PHASE1_INITIALIZATION_FAILED, 0, 0, 3, 0);
	if (!SeInitSystem())
		KeBugCheck(SECURITY1_INITIALIZATION_FAILED);
	InbvUpdateProgressBar(10);

	create_root_link(loader);
	if (!MmInitSystem(1, loader))
		KeBugCheck(MEMORY1_INITIALIZATION_FAILED);
	share_nls_tables();
	RtlpInitializeLocaleTable();

	/* The cache, then the registry, which needs it. */
	if (!CcInitializeCacheManager())
		KeBugCheck(CACHE_INITIALIZATION_FAILED);
	if (!CmInitSystem1())
		KeBugCheck(CONFIG_INITIALIZATION_FAILED);
	CcPfInitializePrefetcher();
	InbvUpdateProgressBar(15);

	/* The registry knows the time zone. */
	update_time_zone(&boottime, resetbias);

	if (!FsRtlInitSystem())
		KeBugCheck(FILE_INITIALIZATION_FAILED);
	RtlInitializeRangeListPackage();
	HalReportResourceUsage();
	KdDebuggerInitialize1(loader);
	if (!PpInitSystem())
		KeBugCheck(PP1_INITIALIZATION_FAILED);
	InbvUpdateProgressBar(20);

	if (!LpcInitSystem())
		KeBugCheck(LPC_INITIALIZATION_FAILED);
	if (options != NULL) {
		altshell = read_safe_boot(kernel, options);

		/* TODO: IopInitializeBootLogging(loader, buf->BootlogHeader) */
		if (strstr(options, "BOOTLOG") &&
		    NT_SUCCESS(find_message(kernel, BOOTLOG_ENABLED, &msg)))
			InbvDisplayString((PCSTR)msg->Text);
	}
	InbvUpdateProgressBar(25);

	KdpTimeSlipPending = 0;
	XIPInit(loader);

	/* Drivers.  They get the bar from 25 to 75 percent for themselves. */
	InbvSetProgressBarSubset(25, 75);
	if (!IoInitSystem(loader))
		KeBugCheck(IO1_INITIALIZATION_FAILED);
	InbvSetProgressBarSubset(0, 100);

	if (InitSafeBootMode != 0)
		write_safe_boot_key(altshell);
	if (InitIsWinPEMode)
		write_minint_key();

	/* FIXME: This doesn't do anything for now */
	MmArmInitSystem(2, loader);
	InbvUpdateProgressBar(80);

#if defined(_M_IX86)
	/* 16-bit programs */
	KeI386VdmInitialize();
#endif
	if (!PoInitSystem(1))
		KeBugCheck(INTERNAL_POWER_ERROR);
	InbvUpdateProgressBar(90);

	/* This loads ntdll, which every user process needs. */
	if (!PsInitSystem(loader))
		KeBugCheck(PROCESS1_INITIALIZATION_FAILED);

	/* Nobody may touch what the boot loader left after this. */
	if (loader == KeLoaderBlock)
		KeLoaderBlock = NULL;
	MmFreeLoaderBlock(loader);

	if (!SeRmInitPhase1())
		KeBugCheck(PROCESS1_INITIALIZATION_FAILED);
	InbvUpdateProgressBar(100);
	if (InbvBootDriverInstalled)
		FinalizeBootLogo();
	InbvEnableDisplayString(TRUE);

	smss = &buf->ProcessInfo;
	start_smss(buf, &params, &env);

	/* If smss is gone within 5 seconds, something is badly wrong. */
	timeout.QuadPart = Int32x32To64(5, -10000000);
	status = ZwWaitForSingleObject(smss->ProcessHandle, FALSE, &timeout);
	if (status == STATUS_SUCCESS) {
		DPRINT1("INIT: Session Manager terminated.\n");
		KeBugCheck(SESSION5_INITIALIZATION_FAILED);
	}
	ZwClose(smss->ThreadHandle);
	ZwClose(smss->ProcessHandle);

	size = 0;
	ZwFreeVirtualMemory(NtCurrentProcess(), (PVOID *)&env, &size,
	    MEM_RELEASE);
	size = 0;
	ZwFreeVirtualMemory(NtCurrentProcess(), (PVOID *)&params, &size,
	    MEM_RELEASE);

	ExpInitializationPhase++;
	ExFreePoolWithTag(buf, TAG_INIT);
}

/*
 * Accept a boot loader of Windows 2003 or newer.
 */
CODE_SEG("INIT")
static BOOLEAN
loader_is_valid(PLOADER_PARAMETER_BLOCK loader)
{
	PLOADER_PARAMETER_EXTENSION ext = loader->Extension;

	if (ext->Size < EXTENSION_MIN_SIZE)
		return FALSE;
	if (ext->MajorVersion > VER_PRODUCTMAJORVERSION)
		return TRUE;
	if (ext->MajorVersion < VER_PRODUCTMAJORVERSION)
		return FALSE;
	if (ext->MinorVersion < VER_PRODUCTMINORVERSION)
		return FALSE;
	return TRUE;
}

/*
 * Find out whether we start the text mode setup, and whether we came over
 * the network.
 */
CODE_SEG("INIT")
static VOID
read_setup_flags(PLOADER_PARAMETER_BLOCK loader)
{
	ExpInTextModeSetup = FALSE;
	IoRemoteBootClient = FALSE;
	if (loader->SetupLdrBlock == NULL)
		return;

	if (loader->SetupLdrBlock->Flags & SETUPLDR_TEXT_MODE)
		ExpInTextModeSetup = TRUE;
	if (loader->SetupLdrBlock->Flags & SETUPLDR_REMOTE_BOOT) {
		IoRemoteBootClient = TRUE;
		ASSERT(!_memicmp(loader->ArcBootDeviceName, "net(0)", 6));
	}
}

/*
 * Handle the boot options that take memory away, given in megabytes.
 */
CODE_SEG("INIT")
static VOID
read_memory_options(PLOADER_PARAMETER_BLOCK loader, PCHAR options)
{
	PCHAR value;
	ULONG pages;

	value = option_value(options, "PERFMEM");
	if (value != NULL) {
		pages = atol(value) * (1024 * 1024 / PAGE_SIZE);
		if (pages != 0) {
			/* FIXME: TODO */
			DPRINT1("BBT performance mode not yet supported."
			    "/PERFMEM option ignored.\n");
		}
	}

	value = option_value(options, "BURNMEMORY");
	if (value != NULL) {
		pages = atol(value) * (1024 * 1024 / PAGE_SIZE);
		if (pages != 0)
			burn_memory(loader, pages, LoaderBad);
	}
}

/*
 * Pretend that the machine has less memory: take pages from the end of the
 * free memory, before the memory manager sees it.
 */
CODE_SEG("INIT")
static VOID
burn_memory(PLOADER_PARAMETER_BLOCK loader, ULONG_PTR pages,
    TYPE_OF_MEMORY type)
{
	PLIST_ENTRY head = &loader->MemoryDescriptorListHead, e;
	PMEMORY_ALLOCATION_DESCRIPTOR md;

	DPRINT1("Burn RAM amount: %lu pages\n", pages);

	for (e = head->Blink; e != head; e = e->Blink) {
		md = CONTAINING_RECORD(e, MEMORY_ALLOCATION_DESCRIPTOR,
		    ListEntry);
		if (md->MemoryType != LoaderFree &&
		    md->MemoryType != LoaderFirmwareTemporary)
			continue;

		if (md->PageCount > pages) {
			/* Nobody misses the pages we leave out here. */
			md->PageCount -= pages;
			break;
		}
		md->MemoryType = type;
		pages -= md->PageCount;
		if (pages == 0)
			break;
	}
}

/*
 * Use the language tables where the boot loader put them.
 */
CODE_SEG("INIT")
static VOID
find_nls_tables(PNLS_DATA_BLOCK nls)
{
	ExpNlsTableBase = nls->AnsiCodePageData;
	ExpAnsiCodePageDataOffset = 0;
	ExpOemCodePageDataOffset = (ULONG)((ULONG_PTR)nls->OemCodePageData -
	    (ULONG_PTR)nls->AnsiCodePageData);
	ExpUnicodeCaseTableDataOffset =
	    (ULONG)((ULONG_PTR)nls->UnicodeCodePageData -
	    (ULONG_PTR)nls->AnsiCodePageData);
	use_nls_tables();
}

/*
 * Make the runtime library use the tables at ExpNlsTableBase.
 */
CODE_SEG("INIT")
static VOID
use_nls_tables(VOID)
{
	ULONG_PTR base = (ULONG_PTR)ExpNlsTableBase;

	RtlInitNlsTables((PVOID)(base + ExpAnsiCodePageDataOffset),
	    (PVOID)(base + ExpOemCodePageDataOffset),
	    (PVOID)(base + ExpUnicodeCaseTableDataOffset), &ExpNlsTableInfo);
	RtlResetRtlTranslations(&ExpNlsTableInfo);
}

/*
 * Move the language tables into the pool, because the memory of the boot
 * loader will be freed.
 */
CODE_SEG("INIT")
static VOID
copy_nls_tables(PLOADER_PARAMETER_BLOCK loader)
{
	PLIST_ENTRY head = &loader->MemoryDescriptorListHead, e;
	PMEMORY_ALLOCATION_DESCRIPTOR md;
	PNLS_DATA_BLOCK nls;
	ULONG_PTR base;
	SIZE_T sizes[3] = {0, 0, 0};
	ULONG n = 0;

	for (e = head->Flink; e != head; e = e->Flink) {
		md = CONTAINING_RECORD(e, MEMORY_ALLOCATION_DESCRIPTOR,
		    ListEntry);
		if (md->MemoryType != LoaderNlsData)
			continue;
		ExpNlsTableSize += md->PageCount * PAGE_SIZE;
		sizes[n] = md->PageCount * PAGE_SIZE;
		n++;
		ASSERT(n < 4);
	}

	ExpNlsTableBase = ExAllocatePoolWithTag(NonPagedPool, ExpNlsTableSize,
	    TAG_RTLI);
	if (ExpNlsTableBase == NULL)
		KeBugCheck(PHASE0_INITIALIZATION_FAILED);

	nls = loader->NlsData;
	base = (ULONG_PTR)ExpNlsTableBase;
	if (n == 1) {
		/* The loader of Windows puts all three in one block. */
		RtlCopyMemory(ExpNlsTableBase, nls->AnsiCodePageData,
		    ExpNlsTableSize);
	} else {
		/*
		 * HACK: Our loader gives each table a block of its own.  The
		 * offsets stay right only if it loads them back to back.
		 */
		RtlCopyMemory((PVOID)base, nls->AnsiCodePageData, sizes[0]);
		RtlCopyMemory((PVOID)(base + sizes[0]), nls->OemCodePageData,
		    sizes[1]);
		RtlCopyMemory((PVOID)(base + sizes[0] + sizes[1]),
		    nls->UnicodeCodePageData, sizes[2]);
	}
	use_nls_tables();
}

/*
 * Set NtSystemRoot from the boot path, which ends in a backslash.  The
 * string itself is in the page that all processes can read.
 */
CODE_SEG("INIT")
static VOID
set_system_root(PCHAR bootpath)
{
	CHAR buf[256];
	ANSI_STRING path;
	NTSTATUS status;

	sprintf(buf, "C:%s", bootpath);
	RtlInitString(&path, buf);
	buf[--path.Length] = ANSI_NULL;

	RtlInitEmptyUnicodeString(&NtSystemRoot, SharedUserData->NtSystemRoot,
	    sizeof(SharedUserData->NtSystemRoot));
	status = RtlAnsiStringToUnicodeString(&NtSystemRoot, &path, FALSE);
	if (!NT_SUCCESS(status))
		KeBugCheck(SESSION3_INITIALIZATION_FAILED);
}

/*
 * Set up the locks and lists of the executive.  None of this allocates.
 */
CODE_SEG("INIT")
static VOID
init_executive0(VOID)
{
	ExpResourceInitialization();
	ExInitializeFastMutex(&ExpEnvironmentLock);
	ExpInitLookasideLists();
	InitializeListHead(&ExpFirmwareTableProviderListHead);
	ExInitializeResourceLite(&ExpFirmwareTableResource);
	ExInitializeResourceLite(&ExpTimeRefreshLock);
	ExSuiteMask = 0xFFFFFFFF;
}

/*
 * Tell the debugger which drivers the boot loader loaded.  It knows the
 * first two images, the kernel and the HAL, already.
 */
CODE_SEG("INIT")
static VOID
load_boot_symbols(PLOADER_PARAMETER_BLOCK loader)
{
	PLIST_ENTRY head = &loader->LoadOrderListHead, e;
	PLDR_DATA_TABLE_ENTRY image;
	CHAR name[256];
	STRING str;
	PWCHAR src;
	NTSTATUS status;
	ULONG i, n, len;

	for (e = head->Flink, i = 0; e != head; e = e->Flink, i++) {
		if (i < 2)
			continue;

		image = CONTAINING_RECORD(e, LDR_DATA_TABLE_ENTRY,
		    InLoadOrderLinks);
		if (image->FullDllName.Buffer[0] != L'\\') {
			status = RtlStringCbPrintfA(name, sizeof(name),
			    "%S\\System32\\Drivers\\%wZ",
			    &SharedUserData->NtSystemRoot[2],
			    &image->BaseDllName);
		} else {
			src = image->FullDllName.Buffer;
			len = image->FullDllName.Length / sizeof(WCHAR);
			if (sizeof(name) < len + sizeof(ANSI_NULL))
				status = STATUS_BUFFER_OVERFLOW;
			else {
				n = 0;
				do {
					name[n++] = (CHAR)*src++;
				} while (n < len);
				name[n] = ANSI_NULL;
				status = STATUS_SUCCESS;
			}
		}

		if (NT_SUCCESS(status)) {
			RtlInitString(&str, name);
			DbgLoadImageSymbols(&str, image->DllBase,
			    (ULONG_PTR)PsGetCurrentProcessId());
		}

#ifdef CONFIG_SMP
		if (!MmVerifyImageIsOkForMpUse(image->DllBase))
			KeBugCheckEx(UP_DRIVER_ON_MP_SYSTEM,
			    (ULONG_PTR)image->DllBase, 0, 0, 0);
#endif
	}
}

/*
 * Write out the version as the registry will show it: CmVersionString, such
 * as "5.2", and CmCSDVersionString, such as "Service Pack 2, v.3959".
 */
CODE_SEG("INIT")
static VOID
set_version_strings(PVOID kernel)
{
	CHAR buf[256], version[65];
	PMESSAGE_RESOURCE_ENTRY msg;
	ANSI_STRING str;
	PCHAR end = NULL;
	size_t left = 0;
	NTSTATUS status;

	if (CmNtCSDVersion & 0xFFFF) {
		status = find_message(kernel, WINDOWS_NT_CSD_STRING, &msg);
		if (NT_SUCCESS(status)) {
			RtlInitAnsiString(&str, (PCHAR)msg->Text);
			strip_newline(&str);

			/* 0x0201 is service pack 2a. */
			status = RtlStringCbPrintfA(buf, sizeof(buf),
			    "%Z %u%c", &str, (CmNtCSDVersion & 0xFF00) >> 8,
			    (CmNtCSDVersion & 0xFF) ?
			    'A' + (CmNtCSDVersion & 0xFF) - 1 : ANSI_NULL);
		} else
			status = RtlStringCbPrintfA(buf, sizeof(buf),
			    "CSD %04x", CmNtCSDVersion);
		if (!NT_SUCCESS(status))
			KeBugCheckEx(PHASE0_INITIALIZATION_FAILED, status, 0,
			    0, 0);
	} else {
		/* Without a service pack this is a beta. */
		status = RtlStringCbCopyExA(buf, sizeof(buf),
		    VER_PRODUCTBETA_STR, NULL, &left, 0);
		if (!NT_SUCCESS(status))
			KeBugCheckEx(PHASE0_INITIALIZATION_FAILED, status, 0,
			    0, 0);
		CmCSDVersionString.MaximumLength = sizeof(buf) - (USHORT)left;
	}

	/* A release candidate appends its number. */
	if ((CmNtCSDVersion & 0xFFFF0000) && CmNtCSDReleaseType == 1) {
		if (*buf == '\0') {
			left = sizeof(buf);
			end = buf;
		} else {
			status = RtlStringCbCatExA(buf, sizeof(buf), ", ",
			    &end, &left, 0);
			if (!NT_SUCCESS(status))
				KeBugCheckEx(PHASE0_INITIALIZATION_FAILED,
				    status, 0, 0, 0);
		}
		status = RtlStringCbPrintfA(end, left, "v.%u",
		    (CmNtCSDVersion & 0xFFFF0000) >> 16);
		if (!NT_SUCCESS(status))
			KeBugCheckEx(PHASE0_INITIALIZATION_FAILED, status, 0,
			    0, 0);
	}

	RtlInitAnsiString(&str, buf);
	status = RtlAnsiStringToUnicodeString(&CmCSDVersionString, &str, TRUE);
	if (!NT_SUCCESS(status))
		KeBugCheckEx(PHASE0_INITIALIZATION_FAILED, status, 0, 0, 0);

	status = RtlStringCbPrintfA(version, sizeof(version), "%u.%u",
	    VER_PRODUCTMAJORVERSION, VER_PRODUCTMINORVERSION);
	if (!NT_SUCCESS(status))
		KeBugCheckEx(PHASE0_INITIALIZATION_FAILED, status, 0, 0, 0);
	RtlCreateUnicodeStringFromAsciiz(&CmVersionString, version);
}

/*
 * Convert the length of a clock tick, in units of 100 ns, to milliseconds
 * with 24 bits of fraction.  GetTickCount multiplies by it.
 */
CODE_SEG("INIT")
static ULONG
tick_count_multiplier(ULONG increment)
{
	ULONG ms, rest, fraction = 0, i;

	ms = increment / (10 * 1000);
	rest = increment - ms * (10 * 1000);
	for (i = 0; i < 24; i++) {
		fraction <<= 1;
		rest <<= 1;
		if (rest >= 10 * 1000) {
			rest -= 10 * 1000;
			fraction |= 1;
		}
	}
	return (ms << 24) | fraction;
}

/*
 * Take over the screen and show the boot logo.
 */
CODE_SEG("INIT")
static VOID
show_logo(PLOADER_PARAMETER_BLOCK loader, PCHAR options)
{
	BOOLEAN nogui;

	nogui = options != NULL && strstr(options, "NOGUIBOOT") != NULL;
	SosEnabled = options != NULL && strstr(options, "SOS") != NULL;

	InbvEnableBootDriver(!nogui);
	InbvDriverInitialize(loader, IDB_MAX_RESOURCES);
	if (nogui) {
		InbvNotifyDisplayOwnershipLost(NULL);
		InbvEnableDisplayString(FALSE);
	} else {
		InbvEnableDisplayString(SosEnabled);
		DisplayBootBitmap(SosEnabled);
	}
}

/*
 * Print the name and version of the system.
 */
CODE_SEG("INIT")
static VOID
show_banner(PVOID kernel, PINIT_BUFFER buf)
{
	PMESSAGE_RESOURCE_ENTRY msg;
	PCHAR csd, banner;
	size_t left;
	NTSTATUS found, status;

	found = find_message(kernel, WINDOWS_NT_BANNER, &msg);

	/* VersionBuffer holds the service pack, and after it the banner. */
	csd = buf->VersionBuffer;
	banner = csd;
	left = sizeof(buf->VersionBuffer);
	if (CmCSDVersionString.Length != 0) {
		status = RtlStringCbPrintfExA(csd, left, &banner, &left, 0,
		    ": %wZ", &CmCSDVersionString);
		if (!NT_SUCCESS(status))
			KeBugCheckEx(PHASE1_INITIALIZATION_FAILED, status, 7,
			    0, 0);
	} else
		*banner = ANSI_NULL;
	banner++;
	left--;

	status = RtlStringCbPrintfA(buf->VersionNumber,
	    sizeof(buf->VersionNumber), "%u.%u", VER_PRODUCTMAJORVERSION,
	    VER_PRODUCTMINORVERSION);
	if (!NT_SUCCESS(status))
		KeBugCheckEx(PHASE1_INITIALIZATION_FAILED, status, 7, 0, 0);

	if (NT_SUCCESS(found))
		status = RtlStringCbPrintfA(banner, left, (PCHAR)msg->Text,
		    KERNEL_VERSION_STR, NtBuildLab, buf->VersionNumber,
		    NtBuildNumber & 0xFFFF, csd);
	else
		status = RtlStringCbCopyA(banner, left, "REACTOS (R)\r\n");
	if (!NT_SUCCESS(status))
		KeBugCheckEx(PHASE1_INITIALIZATION_FAILED, status, 7, 0, 0);

	InbvDisplayString(banner);
}

/*
 * Set the system time from the clock of the machine, and store what that
 * clock said in *boottime.  Return TRUE if the time zone was only guessed,
 * so that the time must be set again once there is a registry.
 */
CODE_SEG("INIT")
static BOOLEAN
set_clock(PCHAR options, PLARGE_INTEGER boottime)
{
	LARGE_INTEGER utc, old;
	TIME_FIELDS tf;
	PCHAR year;
	ULONG value = 0;
	BOOLEAN reset = FALSE;

	/* For machines whose clock cannot count past 1999. */
	year = options != NULL ? option_value(options, "YEAR") : NULL;
	if (year != NULL)
		value = atol(year);

	if (!ExCmosClockIsSane || !HalQueryRealTimeClock(&tf))
		return FALSE;
	if (year != NULL)
		tf.Year = (CSHORT)value;

	RtlTimeFieldsToTime(&tf, boottime);
	utc = *boottime;

	/* The clock usually shows local time. */
	if (!ExpRealTimeIsUniversal) {
		if (ExpLastTimeZoneBias == MAXULONG) {
			reset = TRUE;
			ExpLastTimeZoneBias = ExpAltTimeZoneBias;
		}
		ExpTimeZoneBias.QuadPart = Int32x32To64(
		    ExpLastTimeZoneBias * 60, 10000000);
		KiWriteSystemTime(&SharedUserData->TimeZoneBias,
		    ExpTimeZoneBias);
		utc.QuadPart = boottime->QuadPart + ExpTimeZoneBias.QuadPart;
	}

	KeSetSystemTime(&utc, &old, FALSE, NULL);
	PoNotifySystemTimeSet();
	KeBootTime = utc;
	KeBootTimeBias = 0;
	return reset;
}

/*
 * Start the other processors, if this kernel can use them.  Unlike Windows
 * we do not care how many of them a license allows.
 */
CODE_SEG("INIT")
static VOID
start_processors(PCHAR options)
{
#ifdef CONFIG_SMP
	PCHAR value;

	if (options != NULL) {
		/* the most we may ever start */
		value = option_value(options, "NUMPROC");
		if (value != NULL)
			KeNumprocSpecified = atol(value);

		/* the most we may start now; NT6+ and ReactOS */
		value = option_value(options, "BOOTPROC");
		if (value != NULL)
			KeBootprocSpecified = atol(value);

		/* report as many as we could handle; NT6+ and ReactOS */
		if (strstr(options, "MAXPROC"))
			KeMaximumProcessors = MAXIMUM_PROCESSORS;
	}

	KeStartAllProcessors();
#endif
}

/*
 * Print the number of processors and the size of the memory.
 */
CODE_SEG("INIT")
static VOID
show_machine(PVOID kernel, PINIT_BUFFER buf)
{
	PMESSAGE_RESOURCE_ENTRY msg;
	ANSI_STRING mp;
	SIZE_T mb;
	NTSTATUS found, status;

#ifdef CONFIG_SMP
	/* HACK: We should use RtlFindMessage and not only fallback to this */
	RtlInitAnsiString(&mp, "MultiProcessor Kernel\r\n");
#else
	RtlInitAnsiString(&mp, "");
#endif
	strip_newline(&mp);

	found = find_message(kernel, KeNumberProcessors > 1 ?
	    WINDOWS_NT_INFO_STRING_PLURAL : WINDOWS_NT_INFO_STRING, &msg);

	/* The firmware keeps some memory; round up to what was bought. */
	mb = ALIGN_UP_BY(MmNumberOfPhysicalPages * PAGE_SIZE, 1024 * 1024) /
	    (1024 * 1024);

	status = RtlStringCbPrintfA(buf->VersionBuffer,
	    sizeof(buf->VersionBuffer), NT_SUCCESS(found) ? (PCHAR)msg->Text :
	    "%u System Processor [%Iu MB Memory] %Z\r\n",
	    KeNumberProcessors, mb, &mp);
	if (!NT_SUCCESS(status))
		KeBugCheckEx(PHASE1_INITIALIZATION_FAILED, status, 4, 0, 0);
	InbvDisplayString(buf->VersionBuffer);
}

/*
 * Start the worker threads and create the object types of the executive.
 */
CODE_SEG("INIT")
static BOOLEAN
init_executive1(VOID)
{
	ExpInitializeWorkerThreads();
	ExpInitializePushLocks();

	if (!ExpInitializeEventImplementation()) {
		DPRINT1("Executive: Event initialization failed\n");
		return FALSE;
	}
	if (!ExpInitializeEventPairImplementation()) {
		DPRINT1("Executive: Event Pair initialization failed\n");
		return FALSE;
	}
	if (!ExpInitializeMutantImplementation()) {
		DPRINT1("Executive: Mutant initialization failed\n");
		return FALSE;
	}
	if (!ExpInitializeCallbacks()) {
		DPRINT1("Executive: Callback initialization failed\n");
		return FALSE;
	}
	if (!ExpInitializeSemaphoreImplementation()) {
		DPRINT1("Executive: Semaphore initialization failed\n");
		return FALSE;
	}
	if (!ExpInitializeTimerImplementation()) {
		DPRINT1("Executive: Timer initialization failed\n");
		return FALSE;
	}
	if (!ExpInitializeProfileImplementation()) {
		DPRINT1("Executive: Profile initialization failed\n");
		return FALSE;
	}
	if (!ExpUuidInitialization()) {
		DPRINT1("Executive: Uuid initialization failed\n");
		return FALSE;
	}
	if (!ExpInitializeKeyedEventImplementation()) {
		DPRINT1("Executive: Keyed event initialization failed\n");
		return FALSE;
	}
	if (!ExpWin32kInit()) {
		DPRINT1("Executive: Win32 initialization failed\n");
		return FALSE;
	}
	return TRUE;
}

/*
 * Create \ArcName and \Device, the directories for disks and devices, and
 * the link \SystemRoot, through which the kernel finds its own files.
 */
CODE_SEG("INIT")
static VOID
create_root_link(PLOADER_PARAMETER_BLOCK loader)
{
	CHAR buf[256];
	OBJECT_ATTRIBUTES oa;
	UNICODE_STRING link, target;
	ANSI_STRING str;
	HANDLE h;
	NTSTATUS status;

	status = create_directory(L"\\ArcName", SePublicDefaultUnrestrictedSd,
	    &h);
	if (!NT_SUCCESS(status))
		KeBugCheckEx(SYMBOLIC_INITIALIZATION_FAILED, status, 1, 0, 0);
	NtClose(h);

	status = create_directory(L"\\Device", SePublicDefaultUnrestrictedSd,
	    &h);
	if (!NT_SUCCESS(status))
		KeBugCheckEx(SYMBOLIC_INITIALIZATION_FAILED, status, 2, 0, 0);
	ObCloseHandle(h, KernelMode);

	RtlInitAnsiString(&str, "\\SystemRoot");
	status = RtlAnsiStringToUnicodeString(&link, &str, TRUE);
	if (!NT_SUCCESS(status))
		KeBugCheckEx(SYMBOLIC_INITIALIZATION_FAILED, status, 3, 0, 0);
	InitializeObjectAttributes(&oa, &link,
	    OBJ_CASE_INSENSITIVE | OBJ_PERMANENT, NULL,
	    SePublicDefaultUnrestrictedSd);

	/* The boot path ends in a backslash; the link must not. */
	sprintf(buf, "\\ArcName\\%s%s", loader->ArcBootDeviceName,
	    loader->NtBootPathName);
	buf[strlen(buf) - 1] = ANSI_NULL;
	RtlInitString(&str, buf);
	status = RtlAnsiStringToUnicodeString(&target, &str, TRUE);
	if (!NT_SUCCESS(status))
		KeBugCheckEx(SYMBOLIC_INITIALIZATION_FAILED, status, 4, 0, 0);

	status = NtCreateSymbolicLinkObject(&h, SYMBOLIC_LINK_ALL_ACCESS, &oa,
	    &target);
	RtlFreeUnicodeString(&link);
	RtlFreeUnicodeString(&target);
	if (!NT_SUCCESS(status))
		KeBugCheckEx(SYMBOLIC_INITIALIZATION_FAILED, status, 5, 0, 0);
	ObCloseHandle(h, KernelMode);
}

/*
 * Move the language tables from the pool to a section, so that every
 * process can map them, and create the directory \NLS.
 */
CODE_SEG("INIT")
static VOID
share_nls_tables(VOID)
{
	LARGE_INTEGER size, offset = {{0, 0}};
	PVOID base = NULL;
	SIZE_T viewsize = 0;
	HANDLE h;
	NTSTATUS status;

	size.QuadPart = ExpNlsTableSize;
	status = ZwCreateSection(&h, SECTION_ALL_ACCESS, NULL, &size,
	    PAGE_READWRITE, SEC_COMMIT | 0x1, NULL);
	if (!NT_SUCCESS(status))
		KeBugCheckEx(PHASE1_INITIALIZATION_FAILED, status, 1, 0, 0);
	status = ObReferenceObjectByHandle(h, SECTION_ALL_ACCESS,
	    MmSectionObjectType, KernelMode, &ExpNlsSectionPointer, NULL);
	ObCloseHandle(h, KernelMode);
	if (!NT_SUCCESS(status))
		KeBugCheckEx(PHASE1_INITIALIZATION_FAILED, status, 2, 0, 0);

	/* The kernel's own view, which replaces the copy in the pool. */
	status = MmMapViewInSystemSpace(ExpNlsSectionPointer, &base,
	    &ExpNlsTableSize);
	if (!NT_SUCCESS(status))
		KeBugCheckEx(PHASE1_INITIALIZATION_FAILED, status, 3, 0, 0);
	ASSERT(base >= MmSystemRangeStart);
	RtlCopyMemory(base, ExpNlsTableBase, ExpNlsTableSize);
	ExFreePoolWithTag(ExpNlsTableBase, TAG_RTLI);
	ExpNlsTableBase = base;
	use_nls_tables();

	/* The view of the system process. */
	base = NULL;
	status = MmMapViewOfSection(ExpNlsSectionPointer,
	    PsGetCurrentProcess(), &base, 0L, 0L, &offset, &viewsize,
	    ViewShare, 0L, PAGE_READWRITE);
	if (!NT_SUCCESS(status))
		KeBugCheckEx(PHASE1_INITIALIZATION_FAILED, status, 5, 0, 0);
	RtlCopyMemory(base, ExpNlsTableBase, ExpNlsTableSize);
	ExpNlsTableBase = base;

	status = create_directory(L"\\NLS", NULL, &h);
	if (!NT_SUCCESS(status))
		KeBugCheckEx(PHASE1_INITIALIZATION_FAILED, status, 6, 0, 0);
	NtClose(h);
}

/*
 * Read the time zone from the registry and correct the time that set_clock
 * had to set without it.
 */
CODE_SEG("INIT")
static VOID
update_time_zone(PLARGE_INTEGER boottime, BOOLEAN reset)
{
	LARGE_INTEGER utc, old;
	ULONG bias;

	bias = ExpLastTimeZoneBias;
	ExRefreshTimeZoneInformation(boottime);

	if (reset) {
		ExLocalTimeToSystemTime(boottime, &utc);
		KeBootTime = utc;
		KeBootTimeBias = 0;
		KeSetSystemTime(&utc, &old, FALSE, NULL);
	} else if (bias != ExpLastTimeZoneBias)
		ZwSetSystemTime(NULL, NULL);
}

/*
 * Set InitSafeBootMode from the option SAFEBOOT:mode.  Return TRUE if the
 * user wants the alternate shell, a command prompt.
 */
CODE_SEG("INIT")
static BOOLEAN
read_safe_boot(PVOID kernel, PCHAR options)
{
	PMESSAGE_RESOURCE_ENTRY msg;
	PCHAR mode;
	ULONG id = 0;
	BOOLEAN altshell;

	mode = strstr(options, "SAFEBOOT:");
	if (mode == NULL)
		return FALSE;
	mode += 9;

	if (strncmp(mode, "MINIMAL", 7) == 0) {
		InitSafeBootMode = 1;
		mode += 7;
		id = BOOTING_IN_SAFEMODE_MINIMAL;
	} else if (strncmp(mode, "NETWORK", 7) == 0) {
		InitSafeBootMode = 2;
		mode += 7;
		id = BOOTING_IN_SAFEMODE_NETWORK;
	} else if (strncmp(mode, "DSREPAIR", 8) == 0) {
		InitSafeBootMode = 3;
		mode += 8;
		id = BOOTING_IN_SAFEMODE_DSREPAIR;
	} else
		InitSafeBootMode = 0;

	altshell = strncmp(mode, "(ALTERNATESHELL)", 16) == 0;

	if (NT_SUCCESS(find_message(kernel, id, &msg)))
		InbvDisplayString((PCSTR)msg->Text);
	return altshell;
}

/*
 * Leave the safe mode in the registry, for the services and the shell.
 */
CODE_SEG("INIT")
static VOID
write_safe_boot_key(BOOLEAN altshell)
{
	KEY_VALUE_PARTIAL_INFORMATION info;
	OBJECT_ATTRIBUTES oa;
	UNICODE_STRING name;
	HANDLE key, option;
	ULONG len, value;
	NTSTATUS status;

	RtlInitUnicodeString(&name,
	    L"\\REGISTRY\\MACHINE\\SYSTEM\\CURRENTCONTROLSET"
	    L"\\CONTROL\\SAFEBOOT");
	InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE, NULL,
	    NULL);
	status = ZwOpenKey(&key, KEY_ALL_ACCESS, &oa);
	if (!NT_SUCCESS(status))
		return;

	/* The alternate shell is of use only if the registry names one. */
	if (altshell) {
		RtlInitUnicodeString(&name, L"AlternateShell");
		status = NtQueryValueKey(key, &name,
		    KeyValuePartialInformation, &info, sizeof(info), &len);
		if (!NT_SUCCESS(status) && status != STATUS_BUFFER_OVERFLOW)
			altshell = FALSE;
	}

	RtlInitUnicodeString(&name, L"Option");
	InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE, key,
	    NULL);
	status = ZwCreateKey(&option, KEY_ALL_ACCESS, &oa, 0, NULL,
	    REG_OPTION_VOLATILE, &value);
	NtClose(key);
	if (!NT_SUCCESS(status))
		return;

	RtlInitUnicodeString(&name, L"OptionValue");
	NtSetValueKey(option, &name, 0, REG_DWORD, &InitSafeBootMode,
	    sizeof(InitSafeBootMode));
	if (altshell) {
		value = TRUE;
		RtlInitUnicodeString(&name, L"UseAlternateShell");
		NtSetValueKey(option, &name, 0, REG_DWORD, &value,
		    sizeof(value));
	}
	NtClose(option);
}

/*
 * Create the key by which programs see that they run from a CD.
 */
CODE_SEG("INIT")
static VOID
write_minint_key(VOID)
{
	OBJECT_ATTRIBUTES oa;
	UNICODE_STRING name;
	HANDLE key, minint;
	ULONG disposition;
	NTSTATUS status;

	RtlInitUnicodeString(&name,
	    L"\\REGISTRY\\MACHINE\\SYSTEM\\CURRENTCONTROLSET"
	    L"\\CONTROL");
	InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE, NULL,
	    NULL);
	status = ZwOpenKey(&key, KEY_ALL_ACCESS, &oa);
	if (!NT_SUCCESS(status))
		KeBugCheckEx(PHASE1_INITIALIZATION_FAILED, status, 6, 0, 0);

	RtlInitUnicodeString(&name, L"MiniNT");
	InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE, key,
	    NULL);
	status = ZwCreateKey(&minint, KEY_ALL_ACCESS, &oa, 0, NULL,
	    REG_OPTION_VOLATILE, &disposition);
	if (!NT_SUCCESS(status))
		KeBugCheckEx(PHASE1_INITIALIZATION_FAILED, status, 6, 0, 0);

	NtClose(key);
	NtClose(minint);
}

/*
 * Create the first user process and let it run.  The caller frees *paramsp
 * and *envp.
 *
 * The parameters are followed by one buffer of MAX_WIN32_PATH characters
 * for each string in them.
 */
CODE_SEG("INIT")
static VOID
start_smss(PINIT_BUFFER buf, PRTL_USER_PROCESS_PARAMETERS *paramsp,
    PCHAR *envp)
{
	PRTL_USER_PROCESS_PARAMETERS params = NULL;
	UNICODE_STRING name;
	PVOID env = NULL;
	SIZE_T size;
	PWSTR p;
	NTSTATUS status;

	size = sizeof(*params) + MAX_WIN32_PATH * 6 * sizeof(WCHAR);
	status = ZwAllocateVirtualMemory(NtCurrentProcess(), (PVOID *)&params,
	    0, &size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!NT_SUCCESS(status))
		smss_failed(buf, L"allocate Process Parameters", status,
		    SESSION1_INITIALIZATION_FAILED);

	/* It gets the lowest megabyte to itself. */
	params->Length = (ULONG)size;
	params->MaximumLength = (ULONG)size;
	params->Flags = RTL_USER_PROCESS_PARAMETERS_NORMALIZED |
	    RTL_USER_PROCESS_PARAMETERS_RESERVE_1MB;

	size = PAGE_SIZE;
	status = ZwAllocateVirtualMemory(NtCurrentProcess(), &env, 0, &size,
	    MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!NT_SUCCESS(status))
		smss_failed(buf, L"allocate Process Environment", status,
		    SESSION2_INITIALIZATION_FAILED);
	params->Environment = env;

	p = (PWSTR)(params + 1);
	params->CurrentDirectory.DosPath.Buffer = p;
	params->CurrentDirectory.DosPath.MaximumLength =
	    MAX_WIN32_PATH * sizeof(WCHAR);
	RtlCopyUnicodeString(&params->CurrentDirectory.DosPath, &NtSystemRoot);

	p = (PWSTR)((PCHAR)params->CurrentDirectory.DosPath.Buffer +
	    params->CurrentDirectory.DosPath.MaximumLength);
	params->DllPath.Buffer = p;
	params->DllPath.MaximumLength = MAX_WIN32_PATH * sizeof(WCHAR);
	RtlCopyUnicodeString(&params->DllPath,
	    &params->CurrentDirectory.DosPath);
	RtlAppendUnicodeToString(&params->DllPath, L"\\System32");

	p = (PWSTR)((PCHAR)params->DllPath.Buffer +
	    params->DllPath.MaximumLength);
	params->ImagePathName.Buffer = p;
	params->ImagePathName.MaximumLength = MAX_WIN32_PATH * sizeof(WCHAR);

	/* The registry may have replaced the name; do not trust it. */
	if (NtInitialUserProcessBufferType != REG_SZ ||
	    (NtInitialUserProcessBufferLength != MAXULONG &&
	    (NtInitialUserProcessBufferLength < sizeof(WCHAR) ||
	    NtInitialUserProcessBufferLength >
	    sizeof(NtInitialUserProcessBuffer) - sizeof(WCHAR))))
		KeBugCheckEx(SESSION2_INITIALIZATION_FAILED,
		    STATUS_INVALID_PARAMETER, NtInitialUserProcessBufferType,
		    NtInitialUserProcessBufferLength,
		    sizeof(NtInitialUserProcessBuffer));

	/* The image is what comes before the first space. */
	p = NtInitialUserProcessBuffer;
	while (*p != L'\0' && *p != L' ')
		p++;
	params->ImagePathName.Length =
	    (USHORT)((PCHAR)p - (PCHAR)NtInitialUserProcessBuffer);
	RtlCopyMemory(params->ImagePathName.Buffer, NtInitialUserProcessBuffer,
	    params->ImagePathName.Length);
	params->ImagePathName.Buffer[params->ImagePathName.Length /
	    sizeof(WCHAR)] = UNICODE_NULL;

	p = (PWSTR)((PCHAR)params->ImagePathName.Buffer +
	    params->ImagePathName.MaximumLength);
	params->CommandLine.Buffer = p;
	params->CommandLine.MaximumLength = MAX_WIN32_PATH * sizeof(WCHAR);
	RtlAppendUnicodeToString(&params->CommandLine,
	    NtInitialUserProcessBuffer);

	set_smss_environment(params, size);

	name = params->ImagePathName;
	status = RtlCreateUserProcess(&name, OBJ_CASE_INSENSITIVE,
	    RtlDeNormalizeProcessParams(params), NULL, NULL, NULL, FALSE, NULL,
	    NULL, &buf->ProcessInfo);
	if (!NT_SUCCESS(status))
		smss_failed(buf, L"create Session Manager", status,
		    SESSION3_INITIALIZATION_FAILED);

	status = ZwResumeThread(buf->ProcessInfo.ThreadHandle, NULL);
	if (!NT_SUCCESS(status))
		smss_failed(buf, L"resume Session Manager", status,
		    SESSION4_INITIALIZATION_FAILED);

	*paramsp = params;
	*envp = env;
}

/*
 * Write the variables Path, SystemDrive and SystemRoot into the environment
 * of smss, which is size bytes long.
 */
CODE_SEG("INIT")
static VOID
set_smss_environment(PRTL_USER_PROCESS_PARAMETERS params, SIZE_T size)
{
	UNICODE_STRING env, drive, nul = RTL_CONSTANT_STRING(L"");

	/* Each variable ends in a zero, so nul has to be one character long. */
	nul.Length = sizeof(WCHAR);

	RtlInitEmptyUnicodeString(&env, params->Environment, (USHORT)size);
	RtlAppendUnicodeToString(&env, L"Path=");
	RtlAppendUnicodeStringToString(&env, &params->DllPath);
	RtlAppendUnicodeStringToString(&env, &nul);

	drive = NtSystemRoot;
	drive.Length = 2 * sizeof(WCHAR);
	RtlAppendUnicodeToString(&env, L"SystemDrive=");
	RtlAppendUnicodeStringToString(&env, &drive);
	RtlAppendUnicodeStringToString(&env, &nul);

	RtlAppendUnicodeToString(&env, L"SystemRoot=");
	RtlAppendUnicodeStringToString(&env, &NtSystemRoot);
	RtlAppendUnicodeStringToString(&env, &nul);
}

/*
 * Say on the screen what we were unable to do, then stop the system.
 */
CODE_SEG("INIT")
static VOID
smss_failed(PINIT_BUFFER buf, PCWSTR what, NTSTATUS status, ULONG code)
{
	UNICODE_STRING str;

	_snwprintf(buf->DebugBuffer, sizeof(buf->DebugBuffer) / sizeof(WCHAR),
	    L"INIT: Unable to %s. 0x%lx", what, status);
	RtlInitUnicodeString(&str, buf->DebugBuffer);
	ZwDisplayString(&str);
	KeBugCheckEx(code, status, 0, 0, 0);
}

/*
 * Return what follows the equals sign of a boot option, or NULL.
 */
CODE_SEG("INIT")
static PCHAR
option_value(PCHAR options, PCSTR name)
{
	PCHAR p;

	p = strstr(options, name);
	if (p != NULL)
		p = strstr(p, "=");
	return p != NULL ? p + 1 : NULL;
}

/*
 * Look up a message in the resources of the kernel image.
 */
CODE_SEG("INIT")
static NTSTATUS
find_message(PVOID kernel, ULONG id, PMESSAGE_RESOURCE_ENTRY *msg)
{
	return RtlFindMessage(kernel, RT_MESSAGETABLE,
	    MAKELANGID(LANG_NEUTRAL, SUBLANG_NEUTRAL), id, msg);
}

/*
 * Shorten a string by the line end that messages have.
 */
CODE_SEG("INIT")
static VOID
strip_newline(PANSI_STRING str)
{
	while (str->Length > 0 && (str->Buffer[str->Length - 1] == '\r' ||
	    str->Buffer[str->Length - 1] == '\n'))
		str->Length--;
}

/*
 * Create a directory in the object manager that lasts until shutdown.
 */
CODE_SEG("INIT")
static NTSTATUS
create_directory(PCWSTR path, PSECURITY_DESCRIPTOR sd, PHANDLE h)
{
	OBJECT_ATTRIBUTES oa;
	UNICODE_STRING name;

	RtlInitUnicodeString(&name, path);
	InitializeObjectAttributes(&oa, &name,
	    OBJ_CASE_INSENSITIVE | OBJ_PERMANENT, NULL, sd);
	return NtCreateDirectoryObject(h, DIRECTORY_ALL_ACCESS, &oa);
}
