#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Compile production cache code and run without SSDs, DPDK or remote access."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def function(source, name):
    start = source.index(name + '() {')
    # Target helper functions deliberately have no nested shell function defs.
    end = source.index('\n}', start) + 2
    return source[start:end]


def target_checks():
    source = (ROOT / 'target_nvme_takeover.sh').read_text()
    validate = function(source, 'validate_readcache_config')
    namespace = function(source, 'add_nof_namespace')
    setup = 'abort() { printf "%s\\n" "$*" >&2; exit 1; }; info() { :; };\n'
    for mib, size, warm, null, ok in [
        ('0', '256', '0', '0', True), ('512', '128', '1', '0', True),
        ('-1', '256', '0', '0', False), ('foo', '256', '0', '0', False),
        ('08', '256', '0', '0', False), ('1', '3', '0', '0', False),
        ('1', '65537', '0', '0', False), ('1', '256', '2', '0', False),
        ('1', '256', '0', '1', False),
    ]:
        script = setup + validate + '\nvalidate_readcache_config\n'
        result = subprocess.run(['bash', '-eu', '-c', script], text=True, capture_output=True,
            env=dict(os.environ, READ_CACHE_MIB=mib, READ_CACHE_MAX_IO_KIB=size,
                     READ_CACHE_POPULATE_ON_WRITE=warm, READ_CACHE_ENABLED='1', NULL_BDEV_MODE=null))
        assert (result.returncode == 0) == ok, (mib, size, warm, null, result.stderr)
    for size, policy, pct, ok in [
        ('0', 'lru', '50', True), ('1024', 'slru', '30', True),
        ('65536', 'slru', '100', True), ('4', 'slru', '0', True),
        ('65537', 'lru', '50', False), ('1', 'LRU', '50', False),
        ('1', 'bogus', '50', False), ('1', 'lru', '101', False),
        ('1', 'lru', '01', False), ('01', 'lru', '50', False),
    ]:
        script = setup + validate + '\nvalidate_readcache_config\n'
        result = subprocess.run(['bash', '-eu', '-c', script], text=True, capture_output=True,
            env=dict(os.environ, READ_CACHE_MIB='512', READ_CACHE_MAX_IO_KIB=size,
                     READ_CACHE_POPULATE_ON_WRITE='0', READ_CACHE_ENABLED='1',
                     READ_CACHE_POLICY=policy, READ_CACHE_PROTECTED_PCT=pct,
                     NULL_BDEV_MODE='0'))
        assert (result.returncode == 0) == ok, (size, policy, pct, result.stderr)
    for size, policy, pct, extra in [
        ('256', 'lru', '50', '--max-io-bytes 262144'),
        ('0', 'lru', '50', ''),
        ('1024', 'slru', '30', '--max-io-bytes 1048576 --eviction-policy slru --protected-pct 30'),
    ]:
        script = setup + namespace + '\nrun_rpc() { printf "%s\\n" "$*"; };\n'
        script += 'add_nof_namespace "$BASE" 1\n'
        result = subprocess.run(['bash', '-eu', '-c', script], text=True, capture_output=True,
            check=True, env=dict(os.environ, READ_CACHE_MIB='512', READ_CACHE_MAX_IO_KIB=size,
                                READ_CACHE_POPULATE_ON_WRITE='0', READ_CACHE_ENABLED='1',
                                READ_CACHE_POLICY=policy, READ_CACHE_PROTECTED_PCT=pct,
                                NQN='test-nqn', BASE='URMA_RAID0'))
        expected = 'bdev_readcache_create URMA_RAID0 NoFReadCache1 536870912'
        if extra:
            expected += ' ' + extra
        assert result.stdout.splitlines() == [expected,
            'nvmf_subsystem_add_ns test-nqn NoFReadCache1 -n 1'], result.stdout
    for mib, warm in [('0', '0'), ('512', '0'), ('512', '1')]:
        for enabled in ('0', '1'):
            for base in ('Nvme0n1', 'URMA_RAID0'):
                script = setup + namespace + '\nrun_rpc() { printf "%s\\n" "$*"; };\n'
                script += 'add_nof_namespace "$BASE" 1\n'
                result = subprocess.run(['bash', '-eu', '-c', script], text=True, capture_output=True,
                    env=dict(os.environ, READ_CACHE_MIB=mib, READ_CACHE_MAX_IO_KIB='256',
                             READ_CACHE_POPULATE_ON_WRITE=warm, READ_CACHE_ENABLED=enabled, NQN='test-nqn', BASE=base), check=True)
                lines = result.stdout.splitlines()
                if mib == '0':
                    assert lines == [f'nvmf_subsystem_add_ns test-nqn {base} -n 1'], lines
                else:
                    expected = f'bdev_readcache_create {base} NoFReadCache1 536870912 --max-io-bytes 262144'
                    if warm == '1':
                        expected += ' --populate-on-write'
                    if enabled == '0':
                        expected += ' --disabled'
                    assert lines == [expected, 'nvmf_subsystem_add_ns test-nqn NoFReadCache1 -n 1'], lines
    for policy, dirty, slots, age, mib, ok in [
        ('backend_complete', '0', '1024', '1000000', '512', True),
        ('volatile_early_ack_wait_read', '64', '32', '1000', '512', True),
        ('volatile_early_ack_wait_read', '0', '32', '1000', '512', False),
        ('volatile_early_ack_wait_read', '64', '0', '1000', '512', False),
        ('volatile_early_ack_wait_read', '64', '32', '0', '512', False),
        ('volatile_early_ack_wait_read', '64', '32', '1000', '0', False),
        ('backend_complete', '64', '32', '1000', '512', False),
        ('typo', '0', '32', '1000', '512', False),
        ('volatile_early_ack_wait_read', '08', '32', '1000', '512', False),
    ]:
        env = dict(os.environ, READ_CACHE_MIB=mib, READ_CACHE_MAX_IO_KIB='256',
                   READ_CACHE_ENABLED='1', READ_CACHE_POPULATE_ON_WRITE='0', NULL_BDEV_MODE='0',
                   WRITE_ACK_POLICY=policy, DIRTY_MIB=dirty, MAX_PENDING_WRITES=slots,
                   MAX_DIRTY_AGE_US=age)
        script = setup + validate + '\nvalidate_readcache_config\n'
        result = subprocess.run(['bash', '-eu', '-c', script], env=env, text=True, capture_output=True)
        assert (result.returncode == 0) == ok, (env, result.stderr)
        if ok and policy != 'backend_complete':
            script = setup + namespace + '\nrun_rpc() { printf "%s\\n" "$*"; };\n'
            script += 'add_nof_namespace URMA_RAID0 1\n'
            result = subprocess.run(['bash', '-eu', '-c', script], env=dict(env, NQN='test'),
                                    text=True, capture_output=True, check=True)
            assert '--write-ack-policy volatile_early_ack_wait_read' in result.stdout
            assert '--dirty-capacity-bytes 67108864' in result.stdout
            assert '--max-pending-writes 32 --max-dirty-age-us 1000' in result.stdout
    print('PASS takeover: validation before root/bind, unchanged off path, SSD/RAID export and W2 budgets/policy', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sanitize', action='store_true')
    parser.add_argument('--thread-sanitize', action='store_true')
    args = parser.parse_args()
    assert not (args.sanitize and args.thread_sanitize)
    flags = shlex.split(os.environ.get('CC', 'cc')) + [
        '-D_GNU_SOURCE', '-std=gnu11', '-Wall', '-Wextra', '-Werror',
        '-Wno-unused-parameter', '-Wno-unused-function', '-Wno-missing-field-initializers',
        '-ffunction-sections', '-fdata-sections', '-I' + str(ROOT / 'include'),
        '-I' + str(ROOT / 'module/bdev/readcache')]
    flags += shlex.split(os.environ.get('CFLAGS', '')) + ['-UNDEBUG']
    if args.sanitize:
        flags += ['-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-no-pie']
    if args.thread_sanitize:
        flags += ['-fsanitize=thread', '-fno-omit-frame-pointer', '-no-pie']
    with tempfile.TemporaryDirectory(prefix='spdk-readcache-test-') as tmp:
        pool = str(Path(tmp) / 'pool')
        subprocess.run(flags + [str(ROOT / 'test/readcache/pool.c'), '-Wl,--gc-sections',
                                '-o', pool], check=True)
        subprocess.run([pool], check=True)
        for name in ('core', 'bdev', 'rpc', 'writeback', 'profile'):
            binary = str(Path(tmp) / name)
            subprocess.run(flags + (['-Wno-pointer-sign'] if name == 'rpc' else []) + [str(ROOT / 'module/bdev/readcache/readcache.c'),
                str(ROOT / 'module/bdev/readcache/writeback.c'),
                str(ROOT / f'test/readcache/{name}.c'), str(ROOT / 'test/readcache/lease_mock.c'),
                *([str(p) for p in sorted((ROOT / 'lib/json').glob('*.c'))] if name == 'rpc' else []),
                '-Wl,--gc-sections',
                *(['-Wl,--wrap=malloc'] if name == 'core' else []),
                '-pthread', '-o', binary], check=True)
            subprocess.run([binary], check=True, timeout=60)
        subprocess.run(flags + ['-fsyntax-only',
            *[str(p) for p in sorted((ROOT / 'module/bdev/readcache').glob('*.c'))]], check=True)
    subprocess.run(['bash', '-n', str(ROOT / 'target_nvme_takeover.sh')], check=True)
    subprocess.run(['python3', str(ROOT / 'test/readcache/experiment.py')], check=True)
    target_checks()
    # --dry-run here belongs only to SPDK's RPC serializer: it does not connect
    # to a target. No benchmark runner or SSH helper is invoked.
    result = subprocess.run(['python3', str(ROOT / 'scripts/rpc.py'), '--dry-run',
        'bdev_readcache_create', 'URMA_RAID0', 'Cache0', '536870912', '--populate-on-write'],
        cwd=ROOT, text=True, capture_output=True, check=True)
    assert 'bdev_readcache_create' in result.stdout and '536870912' in result.stdout
    assert '"populate_on_write": true' in result.stdout
    result = subprocess.run(['python3', str(ROOT / 'scripts/rpc.py'), '--dry-run',
        'bdev_readcache_set_options', 'Cache0', '--no-enabled', '--clear', '--reset-stats'],
        cwd=ROOT, text=True, capture_output=True, check=True)
    assert '"enabled": false' in result.stdout and '"clear": true' in result.stdout
    result = subprocess.run(['python3', str(ROOT / 'scripts/rpc.py'), '--dry-run',
        'bdev_readcache_create', 'URMA_RAID0', 'Cache0', '536870912',
        '--write-ack-policy', 'volatile_early_ack_wait_read', '--dirty-capacity-bytes', '67108864',
        '--max-pending-writes', '32', '--max-dirty-age-us', '1000'],
        cwd=ROOT, text=True, capture_output=True, check=True)
    assert '"write_ack_policy": "volatile_early_ack_wait_read"' in result.stdout
    assert '"dirty_capacity_bytes": 67108864' in result.stdout
    result = subprocess.run(['python3', str(ROOT / 'scripts/rpc.py'), '--dry-run',
        'bdev_readcache_create', 'URMA_RAID0', 'Cache1', '536870912',
        '--eviction-policy', 'slru', '--protected-pct', '30'],
        cwd=ROOT, text=True, capture_output=True, check=True)
    assert '"eviction_policy": "slru"' in result.stdout
    assert '"protected_pct": 30' in result.stdout and '"max_io_bytes": 0' in result.stdout
    result = subprocess.run(['python3', str(ROOT / 'scripts/rpc.py'), '--dry-run',
        'bdev_readcache_set_options', 'Cache1', '--eviction-policy', 'lru',
        '--capacity-bytes', '268435456', '--clear', '--reset-stats'],
        cwd=ROOT, text=True, capture_output=True, check=True)
    assert '"eviction_policy": "lru"' in result.stdout
    assert '"capacity_bytes": 268435456' in result.stdout
    print('PASS production module/RPC syntax, takeover syntax and CLI request serialization', flush=True)


if __name__ == '__main__':
    main()
