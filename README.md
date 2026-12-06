# CHERI QEMU 10.2 (WyattVO/cheri-qemu-port, branch `cheri-10.2`)

QEMU 10.2 with CHERI support for RISC-V and Arm Morello.

- **CHERI-RISC-V** is the main target. It is checked instruction by
  instruction with [TestRIG](https://github.com/WyattVO/TestRIG-cheri-qemu/tree/testrig-cheri-qemu-10.2),
  against the Sail CHERI-RISC-V reference model and CHERI-Alliance QEMU.
  At system level it is checked by booting CheriBSD.
- **Morello** builds and runs, but TestRIG does not test it (there is no
  RVFI-DII or Sail model for Morello in TestRIG). It is tested only with the
  bare-metal [morello-generated-tests](https://github.com/rems-project/morello-generated-tests),
  which were generated from Arm's specification.

The upstream QEMU documentation is in [README.rst](README.rst), and the
original CHERI-QEMU notes are in [README.CHERI.md](README.CHERI.md).

**AI use.** The changes in this branch were made with AI assistance (Claude).
They were verified with the TestRIG gate rather than taken on trust: the
branch at tag [`cheri-10.2-baseline-20261023`](https://github.com/WyattVO/cheri-qemu-port/tree/cheri-10.2-baseline-20261023)
passes every stage of the gate and every Morello test. Each CHERI-RISC-V bug
fix also has a regression trace or a bare-metal test that fails without it.

## Where this comes from

| Layer | Source |
|---|---|
| QEMU 10.2.0 | upstream QEMU |
| CHERI support (CHERI-RISC-V v9, CHERI-MIPS, Morello) | [CTSRD-CHERI/qemu](https://github.com/CTSRD-CHERI/qemu), QEMU 7.x based |
| Port of that CHERI support to QEMU 10.2 | Kenny Root, [kruton/cheri-qemu](https://github.com/kruton/cheri-qemu) branch `cheri-10.2.0-stacked-commits` (up to `35798f7560`) |
| TestRIG bring-up, bug fixes and CHERI extension policy | Wyatt Voigt, this branch (commits on top, listed below) |

Branches in this fork:

- `cheri-10.2`: this branch, the QEMU 10.2 port.
- `main`: the original QEMU 7.1-based CHERI-QEMU, used as the comparison baseline.
- `rvfi-7.1-fix`: `main` plus a fix that lets 7.1 run under TestRIG at all
  (its RVFI-DII single-step handler was overridden).

## What it does now

- Builds three CHERI system emulators. Two are CHERI-RISC-V:
  - `qemu-system-riscv64xcheri`: CHERI ISA v9 (Xcheri), which is what CheriBSD,
    the Sail model and TestRIG use.
  - `qemu-system-riscv64cheristd`: the draft RISC-V CHERI standard 0.9.3. It
    builds and starts, but nothing tests it yet, because TestRIG has no
    generator for 0.9.3.

  The third is Morello:
  - `qemu-system-morello`: Arm Morello. It passes 3393 of the
    morello-generated-tests; the harness skips the other 2. That is the
    same as the 7.1 baseline. It has no TestRIG or CheriBSD testing.
- Boots CheriBSD (riscv64-purecap). `cheribsdtest-purecap` passes 305 tests with
  10 expected failures, and `cheribsdtest-hybrid` passes 149 with 52, which is
  the same as the 7.1 baseline.
- Supports TestRIG (RVFI-DII) mode when built with `--enable-rvfi-dii`.
- Matches the Sail CHERI-RISC-V v9 model on all 39 QuickCheckVEngine templates
  of the gate (100 random tests each) and on 31 saved regression traces. It
  also passes 32 bare-metal tests for features Sail does not model.
- Passes upstream QEMU v10.2.0's own RISC-V check-tcg tests and qtests, and
  gives the same riscv-arch-test 3.9.1 signatures as upstream. The only
  exceptions are expected: 2 Zacas tests that hit an upstream bug, and
  `bios-tables-test`, which needs a profile CHERI v9 can't offer.
- Refuses CPU extensions that would bypass capability checks (see below).

### Extensions disabled on CHERI CPUs

QEMU 10.2 brings about 100 RISC-V extensions that 7.1 did not have. The ones
below touch memory, addresses, control flow or privileged state without going
through CHERI's checks. Asking for one explicitly (e.g. `-cpu rv64,v=true`) is
an error. A CPU model that enables one implicitly (e.g. `-cpu max`) gets it
turned off with a warning. The list is in `cheri_unsafe_exts[]` in
`target/riscv/tcg/tcg-cpu.c`.

| Extensions | Reason |
|---|---|
| `v`, `zve*`, `zvfh*`, `zvfbf*`, vector crypto (`zvbb`, `zvbc`, `zvk*`) | Vector loads/stores use raw addresses: no bounds or permission checks, no tag clearing |
| `smmpm`, `smnpm`, `ssnpm`, `sspm`, `supm` | Pointer masking rewrites addresses after the capability bounds check |
| `h` | The hypervisor extension is not defined for CHERI (and `hlvx` aborted QEMU) |
| `svrsw60t59b` | PTE bits 59-60 are CHERI permission bits |
| `zcmt` | Jump-table reads are not checked against PCC/DDC |
| `smrnmi` | `mnret` changes privilege without restoring PCC |
| `zicfiss` | Shadow-stack accesses are not checked against DDC |
| `zicfilp` | Capability jumps don't set the landing-pad state |

Also enforced: `mstatus.UXL` is fixed to RV64; 64-bit CHERI builds refuse RV32 CPUs;
and on v9 the `rva22s64`/`rva23s64` profiles are unavailable, because they need
Svpbmt/Svnapot, whose PTE bits are CHERI bits.

## Changes in this branch (Wyatt Voigt)

Every CHERI-RISC-V fix below has a TestRIG regression trace or a bare-metal
test in the TestRIG fork (`regressions/`), so it can't come back unnoticed.

This branch carries the `lock_tag` series, which makes CHERI capability tags
safe under multi-threaded TCG; see [MTTCG](#mttcg) for how to turn it on. It
is off by default, so the results below describe round-robin TCG, and the
device-write (DMA) tag fix in that series applies under MTTCG only.
The upstream qtests in the gate's stage 6 cover the other RISC-V fixes, and
the morello-generated-tests cover the Morello fixes.

**TestRIG (RVFI-DII) mode on QEMU 10.2**

- `a8ad3a05de` Make RVFI-DII mode start and work on QEMU 10.2.
- `039b7598f9` Restore load/store tracing lost in the upstream `tcg-op.c` split.
- `0082dff1cc` Trace capability register writes.
- `9812279785` Report `mtval` for helper-raised illegal instructions.
- `62112cc6b1` Report only 16 bits in `mtval` for illegal compressed instructions.
- `b0f1499dfc` Don't leave a timer interrupt pending after each test reset.
- `c8ba402f56` Translate instruction fetches, so instruction page faults can happen.
- `f6e5606fd7` Report physical, not virtual, memory addresses.

**Capability security**

- `50b913c41e`, `0b5d4a1a2d`, `ff5eed3968`: LR/SC, the 128-bit CAS and Zacas/Zabha
  `amocas` did not clear the tag of an overwritten capability, which allowed
  capability forgery.
- `c8f7accead` DDC/PCC bounds checks missed accesses that wrap past the top of
  the address space.
- `2d5d3f492b` The TLB truncated the CHERI page flags to 8 bits, so CheriBSD's
  load-side revocation never trapped and revoked capabilities survived.
  Found by `cheribsdtest`.

**CHERI extension policy** (see above)

- `616c5ed75d`, `4bbcd8e756`, `62e716177a`, `383f8b4fc7`: disable the unsafe
  extensions, also on bare (`rv64i`) and profile CPUs.
- `ca972d2d15` Keep `mstatus.UXL` read-only.
- `0cb83b7c63`, `ead56e9d8e`, `a5508ecb3a`: RV32 CPUs, `codasip-a730` and the
  S-mode profiles failed at startup.

**Matching the Sail CHERI-RISC-V v9 model**

- `56f1ff379e`, `6f93f2606b`: `cspecialrw` on a reserved SCR aborted QEMU, and
  it returned only the address outside capability mode.
- `64b7c54d98`, `b940469789`: `cbuildcap` unseals the requested value; an
  untagged rederivation of a sentry asserted.
- `c3b235e8b4` Implement `cclear`.
- `11520c2da4` Implement `cgettop`, which was in Sail but never in QEMU.
- `b12c68f64a`, `a61fdf2020`: `ccseal` check order, and `ccopytype` with
  cd = cs1 kept its tag.
- `7293576ada`, `c4d80608ea`, `13aa5a5625`: CSR instructions on capability CSRs
  follow v9; correct CHERI cause without ASR; `mccsr`/`uccsr` writes no longer
  fault.
- `01b83dce17` A byte store-conditional (`sc.b`) to `0xffffffffffffffff` without
  a reservation took a load access fault instead of failing (also in CHERI-QEMU
  7.1).
- Store-conditionals (`sc.b/h/w/d` and the explicit `sc.*.ddc`/`sc.*.cap`)
  checked their authority for Load instead of Store permission, so an SC
  through a Load-only DDC or capability wrote memory (also in CHERI-QEMU 7.1).
- `cbo.inval` only rejected a cache block entirely outside its authority's
  bounds; like `cbo.zero` it now needs the whole block in bounds (riscv-cheri
  spec), since invalidation can re-expose older data and capabilities.
- Capability stores ignored Sdtrig data triggers (watchpoints): the TLB
  slow flags were looked up with the CHERI access type instead of the
  data-store one (a regression from the 10.x TLB rework).
- `mseccfg.PMM` was writable without Smmpm when Smepmp is enabled (upstream
  QEMU bug; pointer masking itself stayed off).
- `2bf17aa9cd` Implement `fpclear`, which was missing.
- `ea51e31ba3` `amocas` with rd = x0 wrote to x0 (an upstream QEMU bug).

**Other RISC-V fixes**

- `cfdb9a165f` `cheri_tag_init` aborted under non-TCG accelerators, such as
  qtest.
- `385c7df638` The hobgoblin boards could not start on 10.2.

**Tracing** (tested on CheriBSD and with ChampSim-Cheri, not TestRIG; see
[SimPoint](#simpoint))

- `8f1144804b` Integer loads and stores done inline by TCG were missing from
  every trace format. Adds the `champsim` and `champsimcheri` formats, records
  the authorising capability (including DDC), and adds `-simpoints`.

**Morello** (tested with the morello-generated-tests, not TestRIG)

- `bdb1dd967a` `get_phys_addr_pmsav7_default` gave the wrong protection type
  for `CPUTLBEntryFull` (broken by the CHERI TLB flag fix `2d5d3f492b`).
- `da1a391963` Store-exclusive used the raw address instead of the checked,
  DDC-relocated one.

### Known differences from the Sail model

These are intentional. TestRIG excludes them, and each is documented in the
TestRIG fork's `regressions/README.md`:

- `mscratch`/`sscratch` are the address field of `mscratchc`/`sscratchc` here,
  as in all CHERI-QEMU versions. Sail keeps them separate.
- QEMU implements the thread-ID capability registers `utidc`/`stidc`/`mtidc`.
  Sail does not.
- In TestRIG mode the machine timer never fires. Sail's timer advances once
  every 100 instructions.

## Building

Tested on Ubuntu 26.04 (GCC 15, Python 3.14). Other Linux distributions need
the same packages under their own names.

```sh
sudo apt install build-essential git ninja-build pkg-config python3 python3-venv \
                 libglib2.0-dev libpixman-1-dev flex bison
git clone -b cheri-10.2 https://github.com/WyattVO/cheri-qemu-port.git
cd cheri-qemu-port && mkdir build && cd build
../configure --target-list=riscv64xcheri-softmmu,riscv64cheristd-softmmu \
    --enable-rvfi-dii --disable-werror --disable-docs
ninja
```

- `--enable-rvfi-dii` is needed only for TestRIG. Leave it out for a plain emulator.
- For `-netdev user` networking, install `libslirp-dev` before configuring.
- The binaries are `build/qemu-system-riscv64xcheri` and
  `build/qemu-system-riscv64cheristd`.
- Alternatively, cheribuild (`./cheribuild.py qemu`) builds QEMU together with
  the rest of the CHERI SDK.

For Morello, use a separate build directory:

```sh
mkdir build-morello && cd build-morello
../configure --target-list=morello-softmmu --disable-werror --disable-docs
ninja
```

## Running

### Boot CheriBSD

Build a CheriBSD disk image with [cheribuild](https://github.com/CTSRD-CHERI/cheribuild):

```sh
./cheribuild.py -d disk-image-riscv64-purecap bbl-baremetal-riscv64-purecap
```

The output goes to `~/cheri/output` by default. Then:

```sh
OUT=~/cheri/output
build/qemu-system-riscv64xcheri -M virt -m 2048 -nographic \
  -bios   $OUT/sdk/bbl/riscv64-purecap/bbl \
  -kernel $OUT/rootfs-riscv64-purecap/boot/kernel/kernel \
  -drive  if=none,file=$OUT/cheribsd-riscv64-purecap.img,id=drv,format=raw,snapshot=on \
  -device virtio-blk-device,drive=drv -device virtio-rng-pci
```

- Log in as `root` (no password).
- Run `cheribsdtest-purecap -a` (expect `passed 305, expectedly failed 10`) and
  `cheribsdtest-hybrid -a` (expect `passed 149, expectedly failed 52`).
- Quit with `shutdown -p now`, or press Ctrl-A then X.
- `snapshot=on` keeps the disk image unchanged.

If cheribuild's CheriBSD build fails on a host with glibc 2.43 or newer
(`incompatible-pointer-types-discards-qualifiers` in host tools), add
`CWARNFLAGS.clang+=-Wno-error=incompatible-pointer-types-discards-qualifiers`
to `tools/build/mk/Makefile.boot` in the CheriBSD source.

### Test it with TestRIG

The TestRIG fork runs everything with one command: the CHERI extension policy
checks, the saved regression traces, the bare-metal tests, every random
template, a three-way vote against CHERI-Alliance QEMU, CheriBSD, and upstream
QEMU's own tests. See
[WyattVO/TestRIG-cheri-qemu](https://github.com/WyattVO/TestRIG-cheri-qemu/tree/testrig-cheri-qemu-10.2)
for setup, then pick how much of it to run:

```sh
cd /path/to/TestRIG-cheri-qemu
G=utils/scripts/testrig-gate.sh
QEMU=/path/to/cheri-qemu-port/build/qemu-system-riscv64xcheri

$G --config utils/gate-profiles/quick-mttcg.conf $QEMU       # every edit, ~2 min
$G --config utils/gate-profiles/pre-commit.conf  $QEMU       # before a commit, ~10 min
$G --config utils/gate-profiles/pre-push.conf    $QEMU 100   # before a push, ~1 h
$G --config utils/gate-profiles/full.conf        $QEMU 100   # the recorded run, ~1 h
$G --config utils/gate-profiles/full-mttcg.conf  $QEMU 100   # the same under MTTCG, ~40 min
```

Every one of them must end with `TESTRIG GATE: PASS`. What to run when:

- **`quick-mttcg` after every edit.** Two minutes, and it covers both thread
  modes, so it catches a broken tag path straight away rather than an hour
  into a long run.
- **`pre-commit` before committing.** No reference QEMU and no CheriBSD boot,
  so it needs nothing but a cross compiler and the Sail model.
- **`pre-push` before pushing.** Every stage, both thread modes, with the vote
  sampled at 20 tests per template instead of 100.
- **`full.conf` and `full-mttcg.conf` are what the recorded results mean.**
  Both are quoted in this README and kept in `reports/gate-runs`.

The profiles expect the reference QEMUs in `~/Projects/CAPSTONE`; override the
paths on the command line (`--cheribsd`, `--alliance`, `--upstream-build`) if
yours are elsewhere. The fork's `docker/` directory builds a container with
this branch and every reference the gate uses.

Where the time goes, if you need to cut a run short: the three-way vote is
about 40 minutes of a `full.conf` run and the 4-hart CheriBSD boot about 22,
while every other stage together is under 20. `--skip vote` and
`--skip cheribsd` are the two big levers.

### Test Morello

TestRIG doesn't cover Morello. Instead, run the bare-metal
[morello-generated-tests](https://github.com/rems-project/morello-generated-tests)
with the pytest harness in `tests/morello`. It needs `pytest-xdist`.

```sh
git clone https://github.com/rems-project/morello-generated-tests.git
cd tests/morello
python3 -m pytest --numprocesses=$(nproc) \
    --morello-tests-dir=/path/to/morello-generated-tests \
    --qemu=/path/to/build-morello/qemu-system-morello
```

Expect `3393 passed, 2 skipped`. Run it after changes to shared code
(`accel/tcg`, `target/cheri-common`, `include/`) as well as `target/arm`:
a RISC-V fix once broke the Morello build.

### MTTCG

CHERI-RISC-V runs under multi-threaded TCG, but not by default: ask for it
with `-accel tcg,thread=multi`. Without that flag every hart runs round-robin
on one host thread, however many `-smp` you give. Both modes are tested and
recorded: round-robin by `full.conf` and MTTCG by `full-mttcg.conf`, or both
in one run with the gate's `--mttcg both`, which repeats only the two stages
the thread mode changes (the bare-metal bench and the CheriBSD boot).

```sh
qemu-system-riscv64xcheri -M virt -smp 4 -accel tcg,thread=multi ...
```

With MTTCG on, capability tags are kept in a byte each with a reader-writer
lock packed into it (`lock_tag`) instead of a bitmap, generated code takes
that lock around every store that may meet a capability, and device writes
take it too, so a DMA write can never leave a tag on the bytes it wrote. The
mode only engages when more than one hart is possible (`-smp N` or
`maxcpus=N`, N > 1); at one hart the bitmap is used whatever the accelerator
is doing.

Round-robin mode keeps the known device-vs-vCPU tag race that
`target/cheri-common/cheri_tagmem.h` documents and `UNSAFE_SINGLE_CORE`
accepts: the DMA tag locking is conditional on MTTCG being on, so the
device-write fix applies under MTTCG only.

Morello has no `lock_tag` support and is not tested under MTTCG, so it
reports no MTTCG support and refuses to start a multi-CPU machine under
`-accel tcg,thread=multi` rather than running unsafely.

To see which mode a running QEMU chose, start it with
`-name debug-threads=on`: under MTTCG its vCPU threads are named
`CPU <n>/TCG`, one per hart, and under round-robin there is a single
`ALL CPUs/TCG`.

### Instruction traces for ChampSim

QEMU writes an instruction trace in the format chosen by
`-cheri-trace-format`, either for the whole run (`-d instr`) or only for one
program, which CheriBSD's `qtrace -u exec -- prog` turns on and off:

| Format | Record | Read by |
| --- | --- | --- |
| `text` (default) | one line per instruction | people |
| `cvtrace` | CHERI binary trace | CHERI trace tools |
| `champsim` | 64-byte `input_instr` | stock ChampSim |
| `champsimcheri` | 128-byte `cheri_instr` | ChampSim-Cheri |

A `cheri_instr` record is an `input_instr` followed by the capability that
authorised the memory access (DDC for integer-mode code) and the first
tagged capability the instruction loaded or stored. The two ChampSim formats
match the ones in
[Charles-E-Williams/cheribsd](https://github.com/Charles-E-Williams/cheribsd),
so its ChampSim-Cheri and Tracing-Scripts read them unchanged.
Tracing-Scripts starts QEMU through the fork's cheribuild; point it at this
QEMU with `--run-dm-<arch>/use-qemu=custom` and
`--run-dm-<arch>/custom-qemu-path=.../qemu-system-riscv64xcheri`.

```sh
qemu-system-riscv64xcheri ... -cheri-trace-format champsimcheri -D prog.trace
# then in the guest:
qtrace -u exec -- ./prog
```

Integer loads and stores used to be missing from every trace format:
TCG's inline fast path never reached the logging helpers. They are now
logged when the translation block is generated with logging on, so turning
tracing off costs nothing.

Only CHERI-RISC-V fills in register operands and branch types. Morello gets
the memory accesses but records no operands.

### SimPoint

`-simpoints` limits tracing to SimPoint windows, so a long benchmark produces
a few short traces instead of one huge one. It needs `-smp 1`. There are two
passes, both started by the SimPoint marker instruction
(`slti zero, zero, 0x3b`, which `qtrace -s exec` issues) and counting user
instructions from `start_pc`. Only the fork's CheriBSD
([Charles-E-Williams/cheribsd](https://github.com/Charles-E-Williams/cheribsd))
has `qtrace -s`; build the disk image from it. `start_pc` is a run-time
address, so link the program statically or turn ASLR off
(`sysctl kern.elf64.aslr.enable=0 kern.elf64.aslr.pie_enable=0`) and add
the load base:

```sh
# 1. Profile: one basic block vector per interval, for the SimPoint tool.
qemu-system-riscv64xcheri ... -smp 1 \
    -simpoints bbv=prog.bb,interval=100000000,start_pc=0x10a40

# 2. Trace the windows SimPoint picked: simpoint_<i>.trace in the current
#    directory, then QEMU shuts down.
qemu-system-riscv64xcheri ... -smp 1 -cheri-trace-format champsimcheri \
    -simpoints file=prog.simpts,interval=100000000,warmup=10000000,start_pc=0x10a40
```

- `format=interval` (default) reads SimPoint's own `.simpts` output.
  `format=range` reads `START END` instruction counts. `format=pc` reads
  `PC COUNT` pairs: a window starts at the execution of PC that has COUNT
  earlier executions (so `COUNT` 0 is the first), as the fork's
  `pc_counter` plugin writes it.
- `filter=process` (default) counts only the process whose page table was
  live at `start_pc`. Use `filter=none` for bare-metal code, where the
  capability snapshot below is empty because there is no page table to walk.
- Counting runs at full speed: an inline countdown is charged per
  translation block and exits only at a window edge. Windows begin on the
  exact instruction, warmup included.
- In `champsimcheri` format, each window opens with one record per tagged
  capability in the process's memory (`cap_op` = PRESIMPOINT), so the
  simulator starts with the right tags.
- `slti zero, zero, 0x3e` stops counting early and closes the BBV or trace
  file. The guest keeps running.

Tested end to end on CheriBSD built from the fork (`riscv64-purecap`): a
user-mode `champsimcheri` trace, a BBV profile with `filter=process`, and
three traced windows. Each window began on its exact instruction and opened
with the process's tagged capabilities (35,821 for the test program). ChampSim-Cheri
loaded every window and found no untagged or out-of-bounds authorising
capability. On that image `cheribsdtest-purecap -a` gives `passed 297,
expectedly failed 9` and `cheribsdtest-hybrid -a` `passed 148, expectedly
failed 51`, with tracing off. These differ from the counts under "Boot
CheriBSD" because the fork's CheriBSD has fewer tests.

## Not done yet

- Rebasing onto QEMU 11.
- Instruction-level testing of Morello (TestRIG has no Morello model), and
  booting CheriBSD for Morello.
- Making vector CHERI-aware, which is needed before it can be enabled.
- Register operands and branch types in Morello's ChampSim traces.
- Testing `riscv64cheristd`: it needs CheriBSD for `riscv64zcheri093-purecap`
  and a Sail model of the 0.9.3 standard
  (CHERI-Alliance/sail-riscv, branch `cheri-0.9.3`).
