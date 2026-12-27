#define STANDALONE
#include <apitest.h>

extern void func_TaskDialog(void);
extern void func_CreateWaitableTimerEx(void);
extern void func_GetQueuedCompletionStatusEx(void);
extern void func_ProcThreadAttributeList(void);
extern void func_CancelIoEx(void);
extern void func_TransmitFile(void);
extern void func_control87_2(void);
extern void func_fpe_flt_rounds(void);
extern void func_SupportedOS(void);
extern void func_UniversalCrt(void);
extern void func_GetVersion(void);

const struct test winetest_testlist[] =
{
	{ "TaskDialog", func_TaskDialog },
	{ "CreateWaitableTimerEx", func_CreateWaitableTimerEx },
	{ "GetQueuedCompletionStatusEx", func_GetQueuedCompletionStatusEx },
	{ "ProcThreadAttributeList", func_ProcThreadAttributeList },
	{ "CancelIoEx", func_CancelIoEx },
	{ "TransmitFile", func_TransmitFile },
	{ "control87_2", func_control87_2 },
	{ "fpe_flt_rounds", func_fpe_flt_rounds },
	{ "SupportedOS", func_SupportedOS },
	{ "UniversalCrt", func_UniversalCrt },
	{ "GetVersion", func_GetVersion },
	{ 0, 0 }
};
