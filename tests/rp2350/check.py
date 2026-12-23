#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build qemu-system-arm and run every RP2350 check. Needs no hardware.

    python3 tests/rp2350/check.py             build, QTests, PIO and guest checks
    python3 tests/rp2350/check.py --build     only build build/rp2350-release
    python3 tests/rp2350/check.py --sanitize  only the QTests, with ASan and UBSan
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
from types import SimpleNamespace

import run as runner

ROOT = runner.ROOT
HERE = runner.HERE
OUT = ROOT / 'build/rp2350'
# Name every optional feature, so the build does not depend on which libraries the
# host has: the binary needs only GLib, pixman and libfdt. Do not enable slirp: its
# virtual timers never settle when a QTest moves the clock to its end.
FEATURES = ['--target-list=arm-softmmu', '--without-default-features', '--enable-tcg',
            '--enable-fdt', '--enable-pixman', '--enable-plugins', '--enable-malloc-trim',
            '--enable-stack-protector', '--disable-werror']
# QOM cast checks sit on per-edge paths and find programming errors only; the
# sanitizer build keeps them.
CONFIGURE = [*FEATURES, '--disable-qom-cast-debug']


def command(*args, **kwargs):
    print('+', *args, flush=True)
    subprocess.run(args, check=True, **kwargs)


def python(*args, **kwargs):
    command(sys.executable, '-B', *args, **kwargs)


def build_qemu(build=ROOT / 'build/rp2350-release'):
    build = Path(build).resolve()
    build.mkdir(parents=True, exist_ok=True)
    if not (build / 'build.ninja').exists():
        command(ROOT / 'configure', *CONFIGURE, cwd=build)
    command('ninja', '-C', build, 'qemu-system-arm')
    return build / 'qemu-system-arm'


def qtests(sanitize):
    tests = sorted(p.with_suffix('') for p in Path('tests/qtest').glob('rp2350-*-test.c'))
    if not tests:
        sys.exit('No RP2350 QTests found')
    if sanitize:
        build = ROOT / 'build/rp2350-san'
        build.mkdir(parents=True, exist_ok=True)
        if not (build / 'build.ninja').exists():
            command(ROOT / 'configure', *FEATURES, '--cc=clang', '--cxx=clang++',
                    '--enable-asan', '--enable-ubsan', '--enable-qom-cast-debug', cwd=build)
        qemu = build / 'qemu-system-arm'
        # Gate address errors and UB. The existing camera QTest also reports
        # leaks at QEMU exit; keep LeakSanitizer separate from this job.
        os.environ['ASAN_OPTIONS'] = 'detect_leaks=0'
        os.environ['UBSAN_OPTIONS'] = 'halt_on_error=1:print_stacktrace=1'
    else:
        qemu = build_qemu()
    qom = 'tests/qtest/qom-test'
    command('ninja', '-C', qemu.parent, *(['qemu-system-arm'] if sanitize else []), *tests, qom)
    # Each QTest client shares one host CPU with its QEMU, as before idle warps
    # stopped targeting TCG's round-robin kick. Independent binaries can overlap.
    cpus = sorted(os.sched_getaffinity(0))[:2]

    def lane(index):
        for test in tests[index::len(cpus)]:
            command('taskset', '-c', str(cpus[index]), qemu.parent / test,
                    env=dict(os.environ, QTEST_QEMU_BINARY=str(qemu)), timeout=300)

    with ThreadPoolExecutor(len(cpus)) as pool:
        list(pool.map(lane, range(len(cpus))))
    # QEMU's own test reads every property of every device on each machine.
    listed = subprocess.run([qemu, '-M', 'help'], check=True, capture_output=True, text=True)
    machines = [line.split()[0] for line in listed.stdout.splitlines() if line.startswith('rp2350')]
    command(qemu.parent / qom, *(arg for name in machines for arg in ('-p', f'/arm/qom/{name}')),
            env=dict(os.environ, QTEST_QEMU_BINARY=str(qemu)), timeout=600)
    return qemu


def download(path, url, digest):
    path.parent.mkdir(parents=True, exist_ok=True)
    if not path.exists():
        command('curl', '-fLsS', '--retry', '3', '--remove-on-error', url, '-o', path)
    if runner.sha(path) != digest:
        sys.exit(f'Wrong SHA-256 for {path}; remove it and retry')
    return path


def toolchain():
    # Bookworm's GCC 12 preserves the fixed A2 stop PCs. ld 2.44 rejects
    # branches to the global wait labels in the pinned flash diagnostics.
    for package, digest in [
        ('g/gcc-arm-none-eabi/gcc-arm-none-eabi_12.2.rel1-1_amd64.deb',
         '2bbd4f4145e9a3669f58ddab6a3190b768949f07cc444d23e98743d905f83e16'),
        ('b/binutils-arm-none-eabi/binutils-arm-none-eabi_2.40-2+18+b1_amd64.deb',
         'c8f9da2a434366bfe5a66a8267cb3b1df028f1d95278715050c222b43e1c221c'),
    ]:
        deb = download(OUT / Path(package).name, 'https://deb.debian.org/debian/pool/main/'
                       + package, digest)
        command('dpkg-deb', '-x', deb, OUT / 'arm')
    os.environ['PATH'] = f"{OUT}/arm/usr/bin:{os.environ['PATH']}"


def rom(manifest):
    pins = json.loads(manifest.read_text())
    return download(OUT / (manifest.stem + '.bin'), pins['rom_url'], pins['rom_sha256'])


def boots(qemu, a4):
    sdk = json.loads(runner.MANIFEST.read_text())['sdk']
    download(OUT / 'boot/picobin.h', f'https://raw.githubusercontent.com/raspberrypi/pico-sdk/{sdk}/'
             'src/common/boot_picobin_headers/include/boot/picobin.h',
             'b9ec52a82d5c13451461b42e3139728a9cff631e81003d5ce0e6845ccff03689')
    rust = OUT / 'flash-rust.o'
    command('rustc', '+1.99.1', '--edition', '2021', '--crate-name', 'rp2350_flash_probe',
            '--crate-type', 'lib', '--target', 'thumbv8m.main-none-eabihf', '--emit=obj',
            '-C', 'opt-level=2', '-C', 'panic=abort', HERE / 'flash-rust.rs', '-o', rust)
    for profile, source, flags in [
        ('', 'boot', []), ('cpu1', 'dual', []), ('relaunch', 'dual', ['-DRELAUNCH']),
        ('reset', 'reset', []), ('dma', 'dma', []),
        ('gateway', 'gateway', []), ('gateway-invalid-entry', 'gateway', ['-DINVALID_ENTRY']),
        ('gateway-unprivileged', 'gateway', ['-DUNPRIVILEGED_CALLER']),
        ('rust', 'rust', ['-mfloat-abi=hard', '-mfpu=fpv5-sp-d16', rust]),
    ]:
        name = 'flash-' + (profile or 'boot')
        elf, image = OUT / (name + '.elf'), OUT / (name + '.bin')
        linker = HERE / ('flash-rust.ld' if source == 'rust' else 'flash-boot.ld')
        command('arm-none-eabi-gcc', '-mcpu=cortex-m33', '-mthumb', '-nostdlib', f'-I{OUT}',
                f'-Wl,-T,{linker}', HERE / f'flash-{source}.S', *flags, '-o', elf)
        command('arm-none-eabi-objcopy', '-O', 'binary', '--gap-fill', '0xff',
                '--pad-to', '0x10400000', elf, image)
        python(HERE / 'run.py', 'run-boot', *(['--' + profile] if profile else []),
               '--qemu', qemu, '--rom', a4, '--image', image, '--output', OUT / (name + '.json'))
    print('SKIP --sdk: needs a full Pico SDK checkout and Arm C++/newlib')


# Known failures: probes whose expectation the datasheet or a measurement later
# contradicted. manifest-a4-peripheral-r2.json holds the corrected versions,
# which must pass. Any change here, including an unexpected pass, is an error.
# Keys are mailbox word indexes per CPU.
XFAIL = {
    # Stale raw-only TRNG probe: RND_SRC_EN works with checks on (§12.12.3,
    # p1123; A2 measurement, DEBUG=0). CPU0 faults only on the user ISR read.
    18: ({3: 0, 4: 1, 12: 1}, {}),
    # Stale cross-core probe: CPU0 SETs FRCE_OFF.PROC1 (§7.4.4, p455;
    # A2 measurement). CPU1 cannot reach its own CLR while held in reset.
    19: ({3: 0, 11: 0x1000000, 12: 7}, None),
    # Stale Bank0 refusal: GPIO0 ISO and DRIVE are RW (§9.11.3, p705).
    # SET 0x120 sticks; only the narrower QSPI model still rejects it.
    22: ({3: 0, 6: 0x136, 7: 0x136, 8: 0x1b6, 9: 0x136, 10: 0x13a, 11: 0x136, 12: 3}, {}),
    # Stale third fault: WRITABLE_M0 resets clear, so uncached stores
    # become reads (§4.4.5, Table 450, pp320-321; see xip-isolation.c).
    30: ({3: 0, 12: 8},) * 2,
    # Stale empty-board assumption: GPIOC samples SIO (§3.6.1.5, pp98-99).
    # Native I2C/touch inputs supply the low word. Only high and paired
    # reads hit the model's no-sample refusal, not a silicon NOCP rule.
    61: ({3: 0, 4: 2, 12: 2},) * 2,
}


def run_case(args):
    known = args.manifest == runner.MANIFEST and args.case in XFAIL
    print('run-case', args.manifest.name, args.case, flush=True)
    args.output.unlink(missing_ok=True)  # Never diagnose a previous run's record.
    try:
        manifest = json.loads(args.manifest.read_text())
        runner.run_case(args, manifest)
        if known:
            raise ValueError('Unexpected pass; review the XFAIL')
    except (ValueError, OSError, KeyError, TypeError, subprocess.SubprocessError) as error:
        record = json.loads(args.output.read_text()) if args.output.exists() else {}
        if known and record and matches_xfail(args.case, manifest, record, error):
            print(f'::warning::XFAIL case {args.case}: {record["case_id"]}: {error}', flush=True)
            return
        print(f'::error::{args.manifest.name} case {args.case}: '
              f'status={record.get("status", "no record")} error={record.get("error", error)}',
              file=sys.stderr, flush=True)
        raise


def matches_xfail(case, manifest, record, error):
    if case == 19:
        status, reason = 'timeout', 'blocked/failed/incomplete execution'
    else:
        status, reason = 'completed', 'public values/faults/canaries/core identity'
    if (str(error) != reason or record.get('status') != status
            or 'error' in record or record['qemu_exitcode'] not in (0, -15)):
        return False
    expected = manifest['cases'][str(case)]['cores']
    differences = []
    for actual, words in zip(record['cores'], expected, strict=True):
        differences.append(None if actual == [0] * len(words) else {
            i: value for i, value in enumerate(actual) if value != words[i]})
    return tuple(differences) == XFAIL[case]


def cases(qemu, a2, a4):
    # build-guests builds the original 90/91. The revised contracts have
    # different guests and must not overwrite the originals.
    revised = OUT / 'r2'
    revised.mkdir(exist_ok=True)
    for n, startup, source in [(90, 'dma-cpu-ns', 'dma-cpu-ns-irq-r2'),
                               (91, 'dma-cpu-ns-raw-r2', 'dma-cpu-ns-raw-r2')]:
        command('arm-none-eabi-gcc', '-mcpu=cortex-m33', '-mthumb', '-mcmse',
                '-ffreestanding', '-fno-builtin', '-Os', '-g', '-nostdlib',
                f'-Wl,-T,{HERE}/dma-cpu-ns.ld', HERE / (startup + '.S'), HERE / (source + '.c'),
                '-o', revised / f'case{n}.elf')
    jobs = []
    for path in [runner.MANIFEST, *sorted(HERE.glob('manifest-a2-*.json'))]:
        for number in json.loads(path.read_text())['cases']:
            jobs.append(SimpleNamespace(case=int(number), qemu=qemu, manifest=path,
                                        guests=revised if path.stem.endswith('-r2') else OUT,
                                        rom=a4 if path == runner.MANIFEST else a2,
                                        output=OUT / f'{path.stem}-{number}.json'))
    if {job.case for job in jobs} != set(range(1, 95)):
        sys.exit('Expected guest cases 1–94')

    # These A4 runs must pass independently of the frozen manifest's XFAILs.
    path = HERE / 'manifest-a4-peripheral-r2.json'
    shutil.copyfile(OUT / 'qmi-flash.bin', revised / 'qmi-flash.bin')
    for n in (18, 19, 22, 30, 61):
        linker = 'isolation.ld' if n == 61 else 'guest.ld'
        extra = [HERE / 'gpioc-input.S'] if n == 61 else []
        command('arm-none-eabi-gcc', '-mcpu=cortex-m33', '-mthumb', '-mcmse',
                '-ffreestanding', '-fno-builtin', '-Os', '-g', '-nostdlib',
                f'-DCASE={n}', f'-Wl,-T,{HERE / linker}', HERE / 'start.S',
                HERE / 'peripheral-r2.c', *extra, '-o', revised / f'case{n}.elf')
        jobs.append(SimpleNamespace(case=n, qemu=qemu, manifest=path, guests=revised,
                                    rom=a4, output=OUT / f'{path.stem}-{n}.json'))
    with ThreadPoolExecutor(4) as pool:
        list(pool.map(run_case, jobs))
    print(f'{len(jobs)} guest runs: {len(XFAIL)} XFAIL, {len(jobs) - len(XFAIL)} passed')


def drivers(qemu, a2, a4):
    def driver(name, *args):
        labels = [arg.lstrip('-') for arg in args if isinstance(arg, str)]
        output = OUT / '-'.join([name, *labels])
        python(HERE / f'test_{name}.py', '--qemu', qemu, '--output', output, *args)

    for name in ['accessctrl_table', 'gpioc_output', 'scr_storage', 'sio_peri_nonsec']:
        driver(name, '--rom', a4)
    for name in ['fetch_containment', 'fifo_wake']:
        driver(name, '--rom', a2)
    for name in ['dma_trace', 'icount_repeat', 'image_boundaries', 'memory_cache', 'proc1_hold',
                 'rcp_salt_reset', 'reset_lifecycle']:
        driver(name)
    for unit in ['isolation', 'secure-user', 'streaming', 'romd']:
        driver('xip_isolation', '--unit', unit)
    for unit in ['lifecycle', 'atomic']:
        driver('dma_policy_lifecycle', '--unit', unit)
    both = ['--rom-a2', a2, '--rom-a4', a4]
    driver('allns_isolation', *both)
    for caller in ['sp', 'su', 'nsp', 'nsu']:
        driver('rom_boundaries', *both, '--caller', caller)
        if caller != 'sp':
            driver('rom_boundaries', *both, '--caller', caller, '--mpu')

    # These independent fail-stop controls deliberately wait out 20-second
    # deadlines. Overlap drivers, never shorten or retry their observations.
    def dma(path):
        driver(path.stem.removeprefix('test_'), '--rom', a2)

    controls = [p for p in sorted(HERE.glob('test_dma_*.py'))
                if p.stem not in ('test_dma_policy_lifecycle', 'test_dma_trace')]
    # Start the two longest series first to avoid a long tail without
    # launching all 27 QEMU processes together on a small CI runner.
    controls.sort(key=lambda p: p.stem not in ('test_dma_cpu_ns_raw_r2', 'test_dma_irq_force_observe'))
    with ThreadPoolExecutor(10) as pool:
        list(pool.map(dma, controls))


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    only = parser.add_mutually_exclusive_group()
    only.add_argument('--sanitize', action='store_true', help='only ASan + UBSan QTests')
    only.add_argument('--build', nargs='?', const=ROOT / 'build/rp2350-release', type=Path,
                      metavar='DIR', help='only build QEMU, in DIR')
    args = parser.parse_args()
    os.chdir(ROOT)
    if args.build:
        build_qemu(args.build)
        return
    qemu = qtests(args.sanitize)
    if args.sanitize:
        return
    for test in ('rp2350-pio-idle-test.py', 'rp2350-pio-skip-test.py',
                 'rp2350-pio-conformance-test.py', 'rp2350-idle-clock-test.py'):
        python(f'tests/functional/{test}', env=dict(os.environ, QEMU=str(qemu)))
    toolchain()
    python('tests/functional/rp2350-pio-coalesce-test.py', env=dict(os.environ, QEMU=str(qemu)))
    python('tests/functional/rp2350-time-paths-test.py', env=dict(os.environ, QEMU=str(qemu)))
    python(HERE / 'run.py', 'build-guests')
    python(HERE / 'test_contract.py')
    a4 = rom(runner.MANIFEST)
    a2 = rom(HERE / 'manifest-a2-rom.json')
    boots(qemu, a4)
    cases(qemu, a2, a4)
    drivers(qemu, a2, a4)


if __name__ == '__main__':
    main()
