/*
 * PROJECT:     anttos API tests
 * LICENSE:     GPL-2.0-or-later (https://spdx.org/licenses/GPL-2.0-or-later)
 * PURPOSE:     What real Windows 7 programs needed and did not find
 */

/*
 * Each test covers one thing that stopped a program we tried: Python 3.8,
 * SumatraPDF 3.5, Rufus 3.22 and micro 2.0.  They check documented
 * behaviour only; the comment above each names the page on
 * learn.microsoft.com.
 *
 * The manifest of this program, win7.manifest, says that it was made for
 * both Windows Vista and Windows 7, as most programs of that time do.
 */

/* The headers hide what is newer than the version we build for. */
#undef _WIN32_WINNT
#define _WIN32_WINNT _WIN32_WINNT_WIN7

#include <sdkddkver.h>
#include <apitest.h>
#include <winsock2.h>
#include <mswsock.h>
#include <commctrl.h>
#include <float.h>

#define GET(dll, name) \
	name##_t name = (name##_t)GetProcAddress(GetModuleHandleW(dll), #name)

/*
 * SumatraPDF imports TaskDialogIndirect by its number, as the import
 * library of the Windows SDK makes it do.
 *
 * windows/win32/api/commctrl/nf-commctrl-taskdialogindirect
 */
START_TEST(TaskDialog)
{
	HMODULE lib;

	lib = LoadLibraryW(L"comctl32.dll");
	ok(lib != NULL, "no comctl32\n");
	ok(GetProcAddress(lib, "TaskDialog") != NULL, "no TaskDialog\n");
	ok(GetProcAddress(lib, "TaskDialogIndirect") != NULL,
	    "no TaskDialogIndirect\n");
	ok(GetProcAddress(lib, MAKEINTRESOURCEA(345)) != NULL, "no 345\n");
}

/*
 * Programs written in Go, such as micro, create such a timer when they
 * start.
 *
 * windows/win32/api/synchapi/nf-synchapi-createwaitabletimerexw
 */
START_TEST(CreateWaitableTimerEx)
{
	typedef HANDLE (WINAPI *CreateWaitableTimerExW_t)(
	    LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
	GET(L"kernel32", CreateWaitableTimerExW);
	LARGE_INTEGER due;
	HANDLE timer;
	DWORD ret;

	if (CreateWaitableTimerExW == NULL) {
		ok(0, "no CreateWaitableTimerExW\n");
		return;
	}

	due.QuadPart = -10000;		/* 1 ms from now */

	/* Without a flag, one wait uses up the signal. */
	timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
	ok(timer != NULL, "error %lu\n", GetLastError());
	ok(SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE), "error %lu\n",
	    GetLastError());
	ret = WaitForSingleObject(timer, 5000);
	ok(ret == WAIT_OBJECT_0, "ret %lu\n", ret);
	ret = WaitForSingleObject(timer, 0);
	ok(ret == WAIT_TIMEOUT, "ret %lu\n", ret);
	CloseHandle(timer);

	/* CREATE_WAITABLE_TIMER_MANUAL_RESET: the signal stays. */
	timer = CreateWaitableTimerExW(NULL, NULL, 1, TIMER_ALL_ACCESS);
	ok(timer != NULL, "error %lu\n", GetLastError());
	ok(SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE), "error %lu\n",
	    GetLastError());
	ret = WaitForSingleObject(timer, 5000);
	ok(ret == WAIT_OBJECT_0, "ret %lu\n", ret);
	ret = WaitForSingleObject(timer, 0);
	ok(ret == WAIT_OBJECT_0, "ret %lu\n", ret);
	CloseHandle(timer);

	/* The access asked for is the access we get. */
	timer = CreateWaitableTimerExW(NULL, NULL, 0, SYNCHRONIZE);
	ok(timer != NULL, "error %lu\n", GetLastError());
	ok(!SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE),
	    "set without the right to\n");
	ok(GetLastError() == ERROR_ACCESS_DENIED, "error %lu\n",
	    GetLastError());
	CloseHandle(timer);
}

/*
 * Go waits for all its files and sockets with this.
 *
 * windows/win32/fileio/getqueuedcompletionstatusex-func
 */
START_TEST(GetQueuedCompletionStatusEx)
{
	typedef BOOL (WINAPI *GetQueuedCompletionStatusEx_t)(HANDLE,
	    OVERLAPPED_ENTRY *, ULONG, PULONG, DWORD, BOOL);
	GET(L"kernel32", GetQueuedCompletionStatusEx);
	OVERLAPPED_ENTRY e[4];
	OVERLAPPED ov[3];
	HANDLE port;
	ULONG n, i;
	BOOL ret;

	if (GetQueuedCompletionStatusEx == NULL) {
		ok(0, "no GetQueuedCompletionStatusEx\n");
		return;
	}

	port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
	ok(port != NULL, "error %lu\n", GetLastError());

	/* Nothing there. */
	SetLastError(0);
	ret = GetQueuedCompletionStatusEx(port, e, 4, &n, 10, FALSE);
	ok(!ret, "got something from an empty port\n");
	ok(GetLastError() == WAIT_TIMEOUT, "error %lu\n", GetLastError());

	/* Three at once, in order, into a larger array. */
	for (i = 0; i < 3; i++)
		PostQueuedCompletionStatus(port, 10 + i, 20 + i, &ov[i]);
	memset(e, 0, sizeof(e));
	n = 0;
	ret = GetQueuedCompletionStatusEx(port, e, 4, &n, 1000, FALSE);
	ok(ret, "error %lu\n", GetLastError());
	ok(n == 3, "n %lu\n", n);
	for (i = 0; i < 3; i++) {
		ok(e[i].dwNumberOfBytesTransferred == 10 + i, "%lu: %lu\n", i,
		    e[i].dwNumberOfBytesTransferred);
		ok(e[i].lpCompletionKey == 20 + i, "%lu: %Iu\n", i,
		    e[i].lpCompletionKey);
		ok(e[i].lpOverlapped == &ov[i], "%lu: %p\n", i,
		    e[i].lpOverlapped);
	}

	/* No more than there is room for; the rest stays. */
	for (i = 0; i < 3; i++)
		PostQueuedCompletionStatus(port, 0, 30 + i, NULL);
	n = 0;
	ret = GetQueuedCompletionStatusEx(port, e, 2, &n, 1000, FALSE);
	ok(ret && n == 2, "ret %d, n %lu\n", ret, n);
	n = 0;
	ret = GetQueuedCompletionStatusEx(port, e, 2, &n, 1000, FALSE);
	ok(ret && n == 1, "ret %d, n %lu\n", ret, n);
	ok(e[0].lpCompletionKey == 32, "key %Iu\n", e[0].lpCompletionKey);
	CloseHandle(port);
}

/*
 * Python starts other programs with a list of the handles to inherit.
 *
 * windows/win32/api/processthreadsapi/
 *	nf-processthreadsapi-initializeprocthreadattributelist
 *	nf-processthreadsapi-updateprocthreadattribute
 */
START_TEST(ProcThreadAttributeList)
{
	typedef BOOL (WINAPI *InitializeProcThreadAttributeList_t)(PVOID,
	    DWORD, DWORD, SIZE_T *);
	typedef BOOL (WINAPI *UpdateProcThreadAttribute_t)(PVOID, DWORD,
	    DWORD_PTR, PVOID, SIZE_T, PVOID, SIZE_T *);
	typedef VOID (WINAPI *DeleteProcThreadAttributeList_t)(PVOID);
	GET(L"kernel32", InitializeProcThreadAttributeList);
	GET(L"kernel32", UpdateProcThreadAttribute);
	GET(L"kernel32", DeleteProcThreadAttributeList);
	WCHAR cmd[] = L"cmd.exe /c exit 7";
	SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, TRUE};
	PROCESS_INFORMATION pi;
	STARTUPINFOEXW si;
	HANDLE event;
	SIZE_T size = 0;
	DWORD code = 0;
	BOOL ret;

	if (InitializeProcThreadAttributeList == NULL ||
	    UpdateProcThreadAttribute == NULL ||
	    DeleteProcThreadAttributeList == NULL) {
		ok(0, "functions missing\n");
		return;
	}

	/* The first call says how much memory it takes. */
	SetLastError(0);
	ret = InitializeProcThreadAttributeList(NULL, 1, 0, &size);
	ok(!ret, "succeeded without memory\n");
	ok(GetLastError() == ERROR_INSUFFICIENT_BUFFER, "error %lu\n",
	    GetLastError());
	ok(size != 0, "size is 0\n");
	if (size == 0)
		return;

	memset(&si, 0, sizeof(si));
	si.StartupInfo.cb = sizeof(si);
	si.lpAttributeList = HeapAlloc(GetProcessHeap(), 0, size);
	ret = InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0,
	    &size);
	ok(ret, "error %lu\n", GetLastError());

	event = CreateEventW(&sa, TRUE, FALSE, NULL);
	ret = UpdateProcThreadAttribute(si.lpAttributeList, 0,
	    PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &event, sizeof(event), NULL,
	    NULL);
	ok(ret, "error %lu\n", GetLastError());

	ret = CreateProcessW(NULL, cmd, NULL, NULL, TRUE,
	    EXTENDED_STARTUPINFO_PRESENT, NULL, NULL, &si.StartupInfo, &pi);
	ok(ret, "error %lu\n", GetLastError());
	if (ret) {
		WaitForSingleObject(pi.hProcess, 30000);
		GetExitCodeProcess(pi.hProcess, &code);
		ok(code == 7, "exit code %lu\n", code);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	}
	DeleteProcThreadAttributeList(si.lpAttributeList);
	HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
	CloseHandle(event);
}

/*
 * Python's asyncio cancels what it no longer waits for.
 *
 * windows/win32/fileio/cancelioex-func
 */
START_TEST(CancelIoEx)
{
	typedef BOOL (WINAPI *CancelIoEx_t)(HANDLE, LPOVERLAPPED);
	GET(L"kernel32", CancelIoEx);
	OVERLAPPED ov[2];
	HANDLE pipe;
	DWORD n, ret;

	if (CancelIoEx == NULL) {
		ok(0, "no CancelIoEx\n");
		return;
	}

	pipe = CreateNamedPipeW(L"\\\\.\\pipe\\win7_apitest",
	    PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED, PIPE_TYPE_BYTE, 1, 512,
	    512, 0, NULL);
	ok(pipe != INVALID_HANDLE_VALUE, "error %lu\n", GetLastError());
	memset(ov, 0, sizeof(ov));
	ov[0].hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);

	/* Wait for a client that never comes. */
	ret = ConnectNamedPipe(pipe, &ov[0]);
	ok(!ret && GetLastError() == ERROR_IO_PENDING, "ret %lu, error %lu\n",
	    ret, GetLastError());

	/* Some other request is not found, and ours goes on. */
	SetLastError(0);
	ok(!CancelIoEx(pipe, &ov[1]), "cancelled nothing\n");
	ok(GetLastError() == ERROR_NOT_FOUND, "error %lu\n", GetLastError());
	ret = WaitForSingleObject(ov[0].hEvent, 0);
	ok(ret == WAIT_TIMEOUT, "ret %lu\n", ret);

	ok(CancelIoEx(pipe, &ov[0]), "error %lu\n", GetLastError());
	ret = WaitForSingleObject(ov[0].hEvent, 5000);
	ok(ret == WAIT_OBJECT_0, "ret %lu\n", ret);
	if (ret == WAIT_OBJECT_0) {
		ret = GetOverlappedResult(pipe, &ov[0], &n, FALSE);
		ok(!ret && GetLastError() == ERROR_OPERATION_ABORTED,
		    "ret %lu, error %lu\n", ret, GetLastError());
	}
	CloseHandle(pipe);
	CloseHandle(ov[0].hEvent);
}

/*
 * Python's asyncio asks for this function when it is loaded.
 *
 * windows/win32/api/mswsock/nf-mswsock-transmitfile
 */
START_TEST(TransmitFile)
{
	GUID guid = WSAID_TRANSMITFILE;
	LPFN_TRANSMITFILE transmit = NULL;
	struct sockaddr_in sin;
	SOCKET server, client, peer;
	WCHAR dir[MAX_PATH], path[MAX_PATH];
	CHAR buf[64] = "";
	WSADATA wsa;
	HANDLE file;
	DWORD n, timeout = 5000;
	int ret, len = sizeof(sin);

	WSAStartup(MAKEWORD(2, 2), &wsa);
	server = socket(AF_INET, SOCK_STREAM, 0);
	client = socket(AF_INET, SOCK_STREAM, 0);
	ret = WSAIoctl(client, SIO_GET_EXTENSION_FUNCTION_POINTER, &guid,
	    sizeof(guid), &transmit, sizeof(transmit), &n, NULL, NULL);
	ok(ret == 0, "error %d\n", WSAGetLastError());
	ok(transmit != NULL, "no function\n");
	if (ret != 0 || transmit == NULL)
		return;

	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	bind(server, (struct sockaddr *)&sin, sizeof(sin));
	listen(server, 1);
	getsockname(server, (struct sockaddr *)&sin, &len);
	ret = connect(client, (struct sockaddr *)&sin, sizeof(sin));
	ok(ret == 0, "error %d\n", WSAGetLastError());
	peer = accept(server, NULL, NULL);
	ok(peer != INVALID_SOCKET, "error %d\n", WSAGetLastError());
	setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout,
	    sizeof(timeout));

	GetTempPathW(MAX_PATH, dir);
	GetTempFileNameW(dir, L"tf", 0, path);
	file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
	    CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, NULL);
	WriteFile(file, "whole file", 10, &n, NULL);
	SetFilePointer(file, 0, NULL, FILE_BEGIN);

	ok(transmit(client, file, 0, 0, NULL, NULL, 0), "error %d\n",
	    WSAGetLastError());
	closesocket(client);
	ret = recv(peer, buf, sizeof(buf) - 1, 0);
	ok(ret == 10, "received %d\n", ret);
	ok(strcmp(buf, "whole file") == 0, "received '%s'\n", buf);

	CloseHandle(file);
	closesocket(peer);
	closesocket(server);
}

/*
 * Python sets the precision of the 80x87 with this before it converts
 * between text and numbers.
 *
 * cpp/c-runtime-library/reference/control87-controlfp-control87-2
 */
START_TEST(control87_2)
{
#ifdef _M_IX86
	typedef int (__cdecl *__control87_2_t)(unsigned int, unsigned int,
	    unsigned int *, unsigned int *);
	__control87_2_t control;
	unsigned int old = 0, x87 = 0, sse = 0;
	USHORT cw = 0;

	control = (__control87_2_t)GetProcAddress(
	    LoadLibraryW(L"ucrtbase.dll"), "__control87_2");
	if (control == NULL) {
		ok(0, "no __control87_2\n");
		return;
	}

	ok(control(0, 0, &old, NULL) == 1, "cannot read\n");
	ok(control(_PC_24, _MCW_PC, &x87, NULL) == 1, "cannot set\n");
	ok((x87 & _MCW_PC) == _PC_24, "x87 %#x\n", x87);
	asm volatile("fnstcw %0" : "=m" (cw));
	ok((cw & 0x300) == 0, "control word %#x\n", cw);
	control(_PC_53, _MCW_PC, &x87, NULL);
	asm volatile("fnstcw %0" : "=m" (cw));
	ok((cw & 0x300) == 0x200, "control word %#x\n", cw);
	control(old, _MCW_PC, &x87, NULL);

	/* The SSE unit has rounding, but no precision. */
	ok(control(_RC_UP, _MCW_RC, NULL, &sse) == 1, "cannot set\n");
	ok((sse & _MCW_RC) == _RC_UP, "sse %#x\n", sse);
	control(_RC_NEAR, _MCW_RC, NULL, &sse);
	ok((sse & _MCW_RC) == _RC_NEAR, "sse %#x\n", sse);
#else
	skip("only on x86\n");
#endif
}

/*
 * This is FLT_ROUNDS of the C standard; Python looks at it when it starts.
 * 1 is to nearest, 2 up, 3 down, 0 toward zero (C11, 5.2.4.2.2).
 */
START_TEST(fpe_flt_rounds)
{
	typedef int (__cdecl *rounds_t)(void);
	typedef int (__cdecl *setround_t)(int);
	HMODULE lib = LoadLibraryW(L"ucrtbase.dll");
	rounds_t rounds;
	setround_t setround;

	rounds = (rounds_t)GetProcAddress(lib, "__fpe_flt_rounds");
	setround = (setround_t)GetProcAddress(lib, "fesetround");
	if (rounds == NULL || setround == NULL) {
		ok(0, "functions missing\n");
		return;
	}
	ok(rounds() == 1, "nearest: %d\n", rounds());
	setround(0x300);		/* FE_TOWARDZERO */
	ok(rounds() == 0, "toward zero: %d\n", rounds());
	setround(0);			/* FE_TONEAREST */
}

/*
 * A program that names Windows 7 in its manifest is to run as on Windows
 * 7, also when it names older versions.  We take the oldest, Vista, and so
 * leave out the API sets, which came with Windows 7.
 *
 * windows/win32/sbscs/application-manifests#supportedos
 * windows/win32/apiindex/windows-apisets
 */
START_TEST(SupportedOS)
{
	ok(LoadLibraryW(L"api-ms-win-core-synch-l1-1-0.dll") != NULL,
	    "error %lu\n", GetLastError());
}

/*
 * Python and all else built with Visual Studio 2015 or later calls the C
 * library by these names.  On Windows 7 an update brings them.
 *
 * cpp/windows/universal-crt-deployment
 */
START_TEST(UniversalCrt)
{
	static const WCHAR *names[] = {
	    L"conio", L"convert", L"environment", L"filesystem", L"heap",
	    L"locale", L"math", L"multibyte", L"process", L"runtime",
	    L"stdio", L"string", L"time", L"utility"
	};
	WCHAR name[64];
	ULONG i;

	for (i = 0; i < ARRAYSIZE(names); i++) {
		wsprintfW(name, L"api-ms-win-crt-%s-l1-1-0.dll", names[i]);
		ok(LoadLibraryW(name) != NULL, "%S: error %lu\n", name,
		    GetLastError());
	}
}

/*
 * Rufus refuses to run on anything older than Windows 7.  This program
 * says that it knows Windows 7, so that is what it should be told.
 *
 * windows/win32/sysinfo/targeting-your-application-at-windows-8-1
 */
START_TEST(GetVersion)
{
	OSVERSIONINFOW info = {sizeof(info)};

	ok(GetVersionExW(&info), "error %lu\n", GetLastError());
	ok(info.dwMajorVersion == 6 && info.dwMinorVersion == 1,
	    "version %lu.%lu\n", info.dwMajorVersion, info.dwMinorVersion);
}
