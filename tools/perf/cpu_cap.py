"""Weak-host simulation for any running port: cap a process to N logical CPUs of this machine on a schedule.

  cpu_cap.py <pid> --cpus 2,4 --step 140:0.7 --step 168:0.5 --step 224:0 [--log <stderr.log>] [--out result.json]

Times are seconds after this tool starts (start it together with the game). At each step the process is placed in a
Job Object with a hard CPU-rate cap of C logical CPUs (C/<logical CPUs> of the machine) and affinity to --cpus;
C = 0 lifts the cap. Start the cap only after the scripted route reaches the content (scripted input usually uses host
time and would desynchronise if the boot ran slowly). With --log, lines containing "fps" are time-stamped and tagged
with the cap in force (point it at the port's stderr log with an fps counter enabled).

A duty-cycle cap approximates a slower CPU; it does not model one. Compare builds side by side (simultaneous runs on
disjoint --cpus sets) and read the game's own frame rate, not only presented fields. Background load on the machine
moves the results by several fps: repeat the baseline in the same batch.
"""
import argparse
import ctypes
import ctypes.wintypes as wt
import json
import os
import time

k32 = ctypes.WinDLL('kernel32', use_last_error=True)
# Explicit prototypes: HANDLE arguments stay pointer-sized on 64-bit Python (ctypes defaults to C int).
k32.CreateJobObjectW.argtypes = [wt.LPVOID, wt.LPCWSTR]
k32.CreateJobObjectW.restype = wt.HANDLE
k32.OpenProcess.argtypes = [wt.DWORD, wt.BOOL, wt.DWORD]
k32.OpenProcess.restype = wt.HANDLE
k32.AssignProcessToJobObject.argtypes = [wt.HANDLE, wt.HANDLE]
k32.AssignProcessToJobObject.restype = wt.BOOL
k32.SetInformationJobObject.argtypes = [wt.HANDLE, ctypes.c_int, wt.LPVOID, wt.DWORD]
k32.SetInformationJobObject.restype = wt.BOOL
k32.QueryInformationJobObject.argtypes = [wt.HANDLE, ctypes.c_int, wt.LPVOID, wt.DWORD, wt.LPDWORD]
k32.QueryInformationJobObject.restype = wt.BOOL
k32.WaitForSingleObject.argtypes = [wt.HANDLE, wt.DWORD]
k32.WaitForSingleObject.restype = wt.DWORD


class BASIC_LIMIT(ctypes.Structure):
    _fields_ = [('PerProcessUserTimeLimit', ctypes.c_int64), ('PerJobUserTimeLimit', ctypes.c_int64),
                ('LimitFlags', wt.DWORD), ('MinimumWorkingSetSize', ctypes.c_size_t),
                ('MaximumWorkingSetSize', ctypes.c_size_t), ('ActiveProcessLimit', wt.DWORD),
                ('Affinity', ctypes.c_size_t), ('PriorityClass', wt.DWORD), ('SchedulingClass', wt.DWORD)]


class CPU_RATE(ctypes.Structure):
    _fields_ = [('ControlFlags', wt.DWORD), ('CpuRate', wt.DWORD)]


JobObjectBasicLimitInformation = 2
JobObjectCpuRateControlInformation = 15
JOB_OBJECT_LIMIT_AFFINITY = 0x10
JOB_OBJECT_CPU_RATE_CONTROL_ENABLE = 0x1
JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP = 0x4


def check(ok, what):
    if not ok:
        raise OSError(ctypes.get_last_error(), what)


def set_cap(job, cpus, mask, logical, rate_active):
    basic, rate = BASIC_LIMIT(), CPU_RATE()
    expected_rate = 0
    if cpus > 0:
        basic.LimitFlags = JOB_OBJECT_LIMIT_AFFINITY
        basic.Affinity = mask
        rate.ControlFlags = JOB_OBJECT_CPU_RATE_CONTROL_ENABLE | JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP
        rate.CpuRate = max(1, min(10000, round(cpus / logical * 10000)))
        expected_rate = rate.CpuRate
    check(k32.SetInformationJobObject(job, JobObjectBasicLimitInformation, ctypes.byref(basic),
                                      ctypes.sizeof(basic)), 'SetInformationJobObject(basic)')
    if cpus > 0 or rate_active:
        check(k32.SetInformationJobObject(job, JobObjectCpuRateControlInformation, ctypes.byref(rate),
                                          ctypes.sizeof(rate)), 'SetInformationJobObject(cpu rate)')
        rate_active = cpus > 0

    q_basic, q_rate = BASIC_LIMIT(), CPU_RATE()
    ret_len = wt.DWORD(0)
    check(k32.QueryInformationJobObject(job, JobObjectBasicLimitInformation, ctypes.byref(q_basic),
                                        ctypes.sizeof(q_basic), ctypes.byref(ret_len)),
          'QueryInformationJobObject(basic)')
    check(k32.QueryInformationJobObject(job, JobObjectCpuRateControlInformation, ctypes.byref(q_rate),
                                        ctypes.sizeof(q_rate), ctypes.byref(ret_len)),
          'QueryInformationJobObject(cpu rate)')
    if cpus > 0:
        if (q_basic.LimitFlags & JOB_OBJECT_LIMIT_AFFINITY) == 0 or q_basic.Affinity != mask:
            raise RuntimeError(f'Job affinity readback mismatch: flags=0x{q_basic.LimitFlags:x} affinity=0x{q_basic.Affinity:x} expected=0x{mask:x}')
        want_flags = JOB_OBJECT_CPU_RATE_CONTROL_ENABLE | JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP
        if (q_rate.ControlFlags & want_flags) != want_flags or q_rate.CpuRate != expected_rate:
            raise RuntimeError(f'Job cpu_rate readback mismatch: flags=0x{q_rate.ControlFlags:x} rate={q_rate.CpuRate} expected={expected_rate}')
    else:
        if (q_basic.LimitFlags & JOB_OBJECT_LIMIT_AFFINITY) != 0:
            raise RuntimeError(f'Job affinity clear readback mismatch: flags=0x{q_basic.LimitFlags:x}')
        if (q_rate.ControlFlags & JOB_OBJECT_CPU_RATE_CONTROL_ENABLE) != 0:
            raise RuntimeError(f'Job cpu_rate clear readback mismatch: flags=0x{q_rate.ControlFlags:x} rate={q_rate.CpuRate}')
    return {
        'rate': expected_rate,
        'rate_active': rate_active,
        'verified_affinity': int(q_basic.Affinity) if (q_basic.LimitFlags & JOB_OBJECT_LIMIT_AFFINITY) else 0,
        'verified_cpu_rate': int(q_rate.CpuRate) if (q_rate.ControlFlags & JOB_OBJECT_CPU_RATE_CONTROL_ENABLE) else 0,
        'verified_rate_flags': int(q_rate.ControlFlags),
    }


def main():
    p = argparse.ArgumentParser()
    p.add_argument('pid', type=int)
    p.add_argument('--cpus', default='2,4')
    p.add_argument('--step', action='append', default=[], help='T:C (seconds : logical CPUs, 0 = no cap)')
    p.add_argument('--log', default='')
    p.add_argument('--out', default='cpu_cap.json')
    a = p.parse_args()
    logical = os.cpu_count() or 1
    mask = sum(1 << int(c) for c in a.cpus.split(','))
    steps = sorted((float(t), float(c)) for t, c in (s.split(':') for s in a.step))
    job = k32.CreateJobObjectW(None, None)
    proc = k32.OpenProcess(0x0100 | 0x0001 | 0x00100000, False, a.pid)  # SET_QUOTA | TERMINATE | SYNCHRONIZE
    if not proc or not k32.AssignProcessToJobObject(job, proc):
        raise SystemExit('cannot attach to pid %d (error %d)' % (a.pid, ctypes.get_last_error()))
    start, cap, offset, rate_active = time.monotonic(), 0.0, 0, False
    record = {'pid': a.pid, 'cpus': a.cpus, 'logical': logical, 'applied': [], 'lines': []}
    while k32.WaitForSingleObject(proc, 500) == 0x102:  # WAIT_TIMEOUT: still running
        now = time.monotonic() - start
        while steps and steps[0][0] <= now:
            _, cap = steps.pop(0)
            try:
                res = set_cap(job, cap, mask, logical, rate_active)
            except (OSError, RuntimeError) as e:
                # Best effort: do not leave the process (which this tool does not own) under an unverified cap.
                k32.SetInformationJobObject(job, JobObjectCpuRateControlInformation, ctypes.byref(CPU_RATE()),
                                            ctypes.sizeof(CPU_RATE))
                k32.SetInformationJobObject(job, JobObjectBasicLimitInformation, ctypes.byref(BASIC_LIMIT()),
                                            ctypes.sizeof(BASIC_LIMIT))
                record['error'] = {'t': round(now, 2), 'cpus': cap, 'message': str(e)}
                json.dump(record, open(a.out, 'w', encoding='utf-8'), indent=1)
                raise SystemExit(f'cap {cap} not applied/verified: {e} (caps lifted)')
            rate_active = res['rate_active']
            record['applied'].append({
                't': round(now, 2), 'cpus': cap, 'rate': res['rate'],
                'verified_affinity': res['verified_affinity'],
                'verified_cpu_rate': res['verified_cpu_rate'],
                'verified_rate_flags': res['verified_rate_flags'],
            })
        if a.log and os.path.exists(a.log):
            with open(a.log, 'rb') as f:
                f.seek(offset)
                chunk = f.read()
            cut = chunk.rfind(b'\n') + 1
            offset += cut
            for line in chunk[:cut].decode('utf-8', 'replace').splitlines():
                if 'fps' in line:
                    record['lines'].append({'t': round(now, 1), 'cpus': cap, 'line': line.strip()})
    json.dump(record, open(a.out, 'w', encoding='utf-8'), indent=1)
    print(a.out, len(record['lines']), 'fps lines')


if __name__ == '__main__':
    main()
