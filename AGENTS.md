# anttos

A Windows NT compatible operating system, forked from ReactOS.
It runs Windows programs and drivers.  Its source should read like OpenBSD.

This file is for people and agents.  Read it before anything else.

## Why

ReactOS holds decades of knowledge about how Windows behaves, but it is hard
to read.  Finding where the kernel starts should take one search, not an
afternoon.  We keep the knowledge and make the source plain.

We follow wu wei: do what fits the nature of the thing and do not force it.
Less code, few dependencies, only as much complexity as the job needs.
We do not rewrite ten million lines.  We delete what we do not use, leave
alone what others maintain, and make the kernel readable file by file while
the system keeps working.

## Plan

1. `./check`: one command that builds, boots in QEMU, runs tests and says
   pass or fail.  Done; everything below depends on it.
2. Delete what we do not need, booting after every cut.
3. Make the startup path readable, then the rest of the kernel over time.
4. Run Windows 7 (NT 6.1) programs.  Drivers come later.
5. Let agents work through the issues day and night, judged by `./check`.

## Where the kernel starts

There is no `main()`.  The path on i386, which is what `./check` tests:

| Step | Function | File |
|---|---|---|
| 1. Boot loader | `BootMain` | `boot/freeldr/freeldr/freeldr.c` |
| 2. Jump to the kernel | `(*KiSystemStartup)(...)` | `boot/freeldr/freeldr/ntldr/winldr.c` |
| 3. Processor setup | `KiSystemStartup` | `ntoskrnl/ke/i386/kiinit.c` |
| 4. Kernel setup | `KiSystemStartupBootStack` | `ntoskrnl/ke/i386/kiinit.c` |
| 5. **Everything else, phase 0** | `ExpInitializeExecutive` | `ntoskrnl/ex/init.c` |
| 6. **Everything else, phase 1** | `Phase1InitializationDiscard` | `ntoskrnl/ex/init.c` |
| 7. First user process, smss | `start_smss` | `ntoskrnl/ex/init.c` |

To learn what the kernel does, start at step 5.
On amd64, step 3 is in `ntoskrnl/ke/amd64/kiinit.c` and step 4 in
`ntoskrnl/ke/amd64/krnlinit.c`; neither is converted yet.

## Where things are

| Directory | What |
|---|---|
| `boot/freeldr` | boot loader |
| `ntoskrnl` | the kernel |
| `hal` | interrupt controllers, timers, buses |
| `drivers` | device drivers and file systems |
| `win32ss` | windows and graphics; its kernel half is win32k |
| `subsystems` | csrss and friends |
| `dll` | user libraries, many of them from Wine |
| `base` | programs, services, shell, setup |
| `sdk` | headers, shared libraries, build tools |
| `modules` | tests and extra programs; optional |

Inside `ntoskrnl`, the directory usually gives the function prefix:

| Directory | Prefix | What |
|---|---|---|
| `ke` | `Ke` `Ki` | scheduler, interrupts, traps, locks |
| `ex` | `Ex` `Exp` | startup, handles, worker threads, system info |
| `mm` | `Mm` `Mi` | memory |
| `ob` | `Ob` `Obp` | named objects and handles |
| `ps` | `Ps` `Psp` | processes and threads |
| `io` | `Io` `Iop` | devices, drivers, files, plug and play |
| `cc` | `Cc` | file cache |
| `config` | `Cm` `Cmp` | registry |
| `se` | `Se` `Sep` | security |
| `lpc` | `Lpc` `Lpcp` | messages between processes |
| `fsrtl` | `FsRtl` | helpers for file systems |
| `po` | `Po` `Pop` | power |
| `kd` `kd64` `kdbg` | `Kd` `Kdp` `Kdb` | kernel debugging |

The second prefix marks a function private to its part of the kernel.

Traps:

- `mm/ARM3` is the main memory manager.  It has nothing to do with ARM
  processors.
- `cache` is mostly an unfinished rewrite of `cc`.  Only `cache/section/io.c`
  and `sptab.c` are built unless `NEWCC` is set.
- Read `ntoskrnl/ntos.cmake` to see which files are really built.

## Building

On Ubuntu 24.04, for i386, outside the source tree:

	apt install gcc-mingw-w64-i686-win32 g++-mingw-w64-i686-win32 \
	    gcc g++ cmake ninja-build bison flex \
	    libgmp-dev libmpc-dev libmpfr-dev
	mkdir ../build && cd ../build
	cmake -G Ninja -DCMAKE_TOOLCHAIN_FILE:FILEPATH=toolchain-gcc.cmake \
	    -DARCH=i386 -DDLL_EXPORT_VERSION=0x600 ../anttos
	ninja ntoskrnl

`ninja bootcd` makes a bootable image.  It builds the whole system.
With `-DENABLE_ROSTESTS=1`, `ninja bootcdregtest` makes an image that
installs itself on an empty disk and runs the tests.

For x64, install the `x86-64` packages and use `-DARCH=amd64`.

- `DLL_EXPORT_VERSION=0x600` is needed.  Without it C++ programs do not
  link: GCC 13's libgcc wants condition variables, which kernel32 exports
  only from NT 6.0.
- The build writes a few files into the source tree, so it cannot be
  read-only.
- In assembly for x64, write `symbol[rip]`.  GNU as turns a plain
  `[symbol]` into a 32-bit address, and drivers are loaded above 4 GB.

## What must not change

Programs and drivers built for Windows depend on these:

- names and arguments of exported functions, listed in the `.spec` files
- layout of public structures, and system call numbers
- `NTAPI` and other calling conventions on anything called from outside

Names used from assembly or another file can change, but only by changing
every user in the same commit.  Search the whole tree first.

Leave code shared with Wine and other projects alone.  See
`media/doc/WINESYNC.txt` and `media/doc/3rd Party Files.txt`.

## Where knowledge may come from

Allowed: public Microsoft documentation and headers, published books, tests
that observe how Windows behaves, Wine and other code whose license fits.

Never: leaked Windows source, the Windows Research Kernel, or decompiled
Microsoft code.  Do not look for it, open it, or write from memory of it.
If you recognise your own output as such code, throw it away and say so.

A commit that adds or changes Windows behaviour names its source: the
document or the test.

## Tests

	./check [build directory]

It builds the system, installs it in QEMU, runs tests and exits 0 or 1.
It needs the packages above plus `qemu-system-x86` and `qemu-utils`.  Run
it before every pull request; CI runs it too.  It tests i386, because the
kernel tests do not build for x64 with GCC.

The lists are in `modules/rostests/check`:

- `check.txt`: the tests to run
- `known.txt`: failures we expect today; any other failure is a regression
- `excluded.txt`: tests left out, and why

When you fix a known failure, remove its line.  Never add a line, or move a
test to `excluded.txt`, to make a change pass.

`modules/rostests` judges our work.  Do not delete it.  Do not change a test
to make your change pass; if a test is wrong, say so in a separate change.

## Style

Follow OpenBSD's style(9).  `ntoskrnl/ke/i386/kiinit.c` is the example.
In converted files this replaces `CODING_STYLE.md`.  Do not mix the two
styles in one file: convert all of it or none of it.

- Indent with tabs, continue lines with four spaces, stay within 80 columns.
- Put the return type on its own line, so `^name(` finds a definition.
- Private functions are `static` and named in plain lower case:
  `measure_cpu_mhz`, not `KiCalculateCpuFrequency`.
- Local variables are short and lower case.  Types and structure members
  keep their NT names.
- Put the most important function first and its helpers below it.
- Return early instead of nesting.

Comments are in English.  Every file opens with why it exists, what it does
and where it fits.  Every function says what it is for.  Inside a function,
explain why; the code already says what.  Delete comments that repeat the
line below them.

Always keep license and author lines.

## Changing code

1. Delete before you rewrite.
2. Do one thing per commit.  Never mix style with behaviour.
3. After a style change, build and compare the machine code with the old
   build.  Explain every difference.
4. Add no abstraction, option or dependency that nothing needs yet.
