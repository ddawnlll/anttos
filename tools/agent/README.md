# The agent loop

`agent` takes one of your issues at a time, lets a coding agent work on it,
runs `./check`, and opens a pull request against the branch `agent`.  GitHub
merges it if its own check passes.  Only you merge `agent` into `master`.

The comment at the top of the script says how it keeps the agent away from
the token and from what judges its work.  What it cannot prevent: the agent
needs the network, so it can leak its own API key.  Use a key with a spending
limit, and a server that holds nothing else.

## What an issue needs

- You opened it, and it has the label `ready`.
- It names what to change and where that is publicly documented.
- For each known test failure it repairs, a line as in `known.txt`:

      gone: kernel32_winetest sync sync.c:123

  Without such a line, a change passes if it breaks nothing.

After three failures the issue gets the label `stuck`, with the reasons in a
comment.  Remove the label to try again.

## GitHub settings

1. Settings, General: allow auto-merge.
2. Create the branch `agent` from `master`.
3. Settings, Rules: for `agent`, require the status check `check`.  Without
   this rule auto-merge does not wait for it.  Do not require reviews.
4. Settings, Rules: for `master`, require a pull request, and forbid force
   pushes.
5. Create the labels `ready`, `stuck` and `needs a person`.
6. Create a fine-grained token for this repository alone, with read and
   write access to contents, issues and pull requests, and nothing else.

Changes to the tests, `check`, `.github`, `tools/agent` or `AGENTS.md` get
the label `needs a person` and are not merged automatically.  The script
decides that, and the token could merge them: keep it on the server only.

## The server

Ubuntu 24.04, 8 processors, 16 GB of memory, 60 GB of disk.  With `/dev/kvm`
the tests take minutes instead of a quarter of an hour.

    apt install git gh rsync bubblewrap ccache cmake ninja-build bison flex \
        gcc g++ gcc-mingw-w64-i686-win32 g++-mingw-w64-i686-win32 \
        libgmp-dev libmpc-dev libmpfr-dev qemu-system-x86 qemu-utils

Ubuntu lets no program make a sandbox unless a profile allows it.  Put this
into `/etc/apparmor.d/bwrap` and run `apparmor_parser -r` on it:

    abi <abi/4.0>,
    include <tunables/global>
    profile bwrap /usr/bin/bwrap flags=(unconfined) {
      userns,
    }

Install `jcode` as `/usr/local/bin/jcode`; the sandbox sees no home
directory.  Make a user for the loop, in the group `kvm`.  As that user,
write `~/agent/config` and make it readable for nobody else:

    GH_TOKEN=...
    AGENT_ENV="JCODE_MEMORY_ENABLED=0 JCODE_NO_TELEMETRY=1 DEEPSEEK_API_KEY=..."

Copy the script out of the repository, so that a merge cannot change it
while it runs, and try one round:

    cp anttos/tools/agent/agent ~/agent/agent
    ~/agent/agent once

Then start `~/agent/agent` without `once`, in `tmux` or as a service that is
not restarted: when it stops, the branch `agent` is broken or GitHub refused
something, and you should look.  Logs are in `~/agent/logs`.

To use another agent, set `AGENT` in the config.  The prompt becomes its last
argument.
