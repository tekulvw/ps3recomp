#!/usr/bin/env python3
"""The native WWS job manager's run loop (runtime/spu/wwsjm/wwsjm_run.inc).

Builds tests/test_wwsjm_run.c with the real SPURS initializer, coordinator,
five workers, policy runner, resolver, MFC engine and drain, and requires:

  * switch unset: the lifted path; the registry is never consulted and no job
    runs natively (the implementation is inert);
  * PS3RECOMP_SPURS_NATIVE_PM=1 and =check: every job of a manufactured list
    runs exactly once across five lanes. The list has two header arrays (one
    with a capacity that is not a power of two, crossing the slot wrap), a
    no-op, a gate opened by dependency decrements and their ready-count wake, a
    report gate and an array switch. Each job sees the registers, context
    words, parameter data, module bytes, gathered inputs, get-buffer
    descriptors and DMA tags the specification gives it. The PPU's completion
    predicate never reports a job whose output is missing, and the final line
    has every lane free and N == S on both arrays.

--mutants: run-loop breaks that the fixture must catch (reservation loss
ignored, a retire that drops the held job, decrements or wakes skipped, the
userdata pointer at the command portion, modules never reloaded, the tag
counter kept across jobs, finish claiming nothing, the switch's array
ignored).
Manufactured modules and lists only; no title code or data.
"""
import argparse
import concurrent.futures
import os
import re
import platform
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

if os.name == 'nt':
    print('SKIP: POSIX fixture'); raise SystemExit(0)
ROOT = Path(__file__).resolve().parents[1]
SPU = ROOT / 'runtime/spu'
UNITS = ['spu_channels.c', 'spu_drain.c', 'spu_lockstep.c', 'spu_coherency.c', 'spu_workload.c', 'spurs_policy.c',
         'spurs_job.c', 'spu_tsp_weak.c', 'spu_vm_pagemap.c', 'spurs_policy_blob_weak.c', 'spu_interp.c']
BASE_ENV = {k: v for k, v in os.environ.items() if not k.startswith(('SPU_', 'SPURS_', 'PS3_', 'PS3RECOMP_'))}
RUN = 'runtime/spu/wwsjm/wwsjm_run.inc'
# (file relative to the repository, old, new)
MUTANTS = {
    'M4-reservation-loss-ignored': (RUN, '        if (!wj_putllc(r, WJ_LINE_LS, r->list_ea, now)) continue;   /* lost: re-read */\n',
                                    '        (void)wj_putllc(r, WJ_LINE_LS, r->list_ea, now);\n'),
    'retire-drops-held-job': (RUN, '    wwsjm_held held = { r->next.valid, r->next.array, r->next.index };',
                              '    wwsjm_held held = { 0, r->next.array, r->next.index };'),
    'decrement-skipped': (RUN, '    for (unsigned d = 0; d < r->plan.dep_count; d++) {', '    for (unsigned d = 0; d < 0; d++) {'),
    'wake-skipped': (RUN, '        wj_ready_store(r, target, value);\n        WJ_COUNT(wakes, 1);',
                     '        (void)target; (void)value;\n        WJ_COUNT(wakes, 1);'),
    'M8-userdata-at-portion': (RUN, '    a.userdata_ls = WJ_PORTION_LS + r->plan.userdata_offset;', '    a.userdata_ls = WJ_PORTION_LS;'),
    'module-never-reloaded': (RUN, '            if (l->skip) { WJ_COUNT(load_skips, 1); continue; }',
                              '            if (l->skip || r->res.n) { WJ_COUNT(load_skips, 1); continue; }'),
    'tags-kept-across-jobs': (RUN, '    r->tags = 0;\n    r->tag_n = 0;\n    r->finishes = 0;',
                              '    r->finishes = 0;'),
    # SPURS_JOB_FAST: a module kept without checking local store holds its bytes;
    # a ready store skipped without reading the byte it would change
    'module-kept-unchecked': (RUN, '                !memcmp(c->ls + l->ls, vm_base + l->ea, l->bytes)) {',
                              '                1) {'),
    'ready-skip-unread': (RUN, '        __atomic_load_n(vm_base + r->spurs_ea + wid, __ATOMIC_ACQUIRE) == value)',
                          '        1)'),
    'finish-claims-nothing': (RUN, '        else if (wj_claim(r, &r->next, 1)) wwsjm_finish_result(&r->next.h, result);',
                              '        else if (0) wwsjm_finish_result(&r->next.h, result);'),
    'context-array-dropped': (RUN, '    a.array = job->array;', '    a.array = 0;'),
    # spec 13.4: the fixed low local store
    'low-ls-not-planted': (RUN, '    wj_plant_low_ls(r);\n    r->tags = 0;', '    r->tags = 0;'),
    'vector-not-planted': (RUN, '    for (unsigned i = 0; i < 4; i++) wwsjm_put32(ls + 4 * i,',
                           '    for (unsigned i = 0; i < 0; i++) wwsjm_put32(ls + 4 * i,'),
    'vector-to-job-return': (RUN, 'wj_bra(SPURS_NATIVE_PM_SLOT_LS(WJ_SVC_IRQ_LANDING))',
                             'wj_bra(SPURS_NATIVE_PM_JOB_RETURN_LS)'),
    'vector-not-bra': (RUN, 'return 0x30000000u | ((target >> 2)', 'return 0x32000000u | ((target >> 2)'),
    'low-zeros-skipped': (RUN, '    memset(ls + 0x10, 0, WJ_JOB_SCRATCH_LS - 0x10);\n', ''),
    'irq-landing-quiet': (RUN, '    [WJ_SVC_IRQ_LANDING] = wj_svc_irq_landing,\n', '    [WJ_SVC_IRQ_LANDING] = wj_svc_release,\n'),
    'kctx-lane-dropped': (RUN, '    wwsjm_put32(ls + WJ_KCTX_LS + 0xC8, r->lane);\n', ''),
    'kctx-instance-dropped': (RUN, '    wwsjm_put32(ls + WJ_KCTX_LS + 0xC4, r->spurs_ea);\n', ''),
    'kctx-select-dropped': (RUN, '    wwsjm_put32(ls + WJ_KCTX_LS + 0xE4, SPURS_PM_SELECT_WORKLOAD_LS);\n', ''),
    'context-moved': (RUN, '    WJ_CTX_LS = 0x1330, ', '    WJ_CTX_LS = 0x1200, '),
    'command-copy-moved': (RUN, '    WJ_PORTION_LS = 0xC00, ', '    WJ_PORTION_LS = 0x1200, '),
    'context-in-job-scratch': (RUN, '    WJ_CTX_LS = 0x1330, ', '    WJ_CTX_LS = 0x80, '),
    # spec v0.5 (5.1, 13.4, 14): interrupt state at entry, the whole kernel context
    'int-enable-not-set': (RUN, '    c->event_mask = 0;\n    c->int_enable = 1;', '    c->event_mask = 0;'),
    'event-mask-not-cleared': (RUN, '    c->event_mask = 0;\n    c->int_enable = 1;', '    c->int_enable = 1;'),
    'service-sets-int-enable': (RUN, '    if (++r->finishes > 1 && r->check)',
                                '    c->int_enable = 1;\n    if (++r->finishes > 1 && r->check)'),
    'kctx-low-not-zeroed': (RUN, '    memset(ls + WJ_KCTX_LS, 0, 0xC0);\n', ''),
    'kctx-workload-addr-dropped': (RUN, '    wwsjm_put32(ls + WJ_KCTX_LS + 0xD4, 0xA00);\n', ''),
    'kctx-unique-id-dropped': (RUN, '    wwsjm_put32(ls + WJ_KCTX_LS + 0xD8, r->wid);\n', ''),
    # spec v0.7 (16, 6.1, 6.5): verify after ready := 0, the in-run flag
    # the verify after ready := 0 does nothing (both exits use it: the claim path and the stop path)
    'verify-skipped': (RUN, 'static int wj_verify(struct wj_run* r)\n{\n', 'static int wj_verify(struct wj_run* r)\n{\n    if (r) return 0;\n'),
    'flag-poll-write-dropped': (RUN, '    if (status == 4) { wj_ready_store(r, r->wid, WWSJM_READY_ON_FLAG); WJ_COUNT(flag_polls, 1); }',
                                '    if (status == 4) { WJ_COUNT(flag_polls, 1); }'),
    # spec v0.6 (5.1, 15): r1 word 1, the stack bytes the ABI stack check tests
    # spec v0.8 (17): the gather list copy, zero-size elements, tags per set
    # the character-creation bug: the list read but never copied to the buffer's end
    'list-copy-missing': (RUN, '        wj_guest_read(r, l->ea, l->bytes, list, list_ls);\n        memcpy(c->ls + list_ls, list, l->bytes);',
                          '        wj_guest_read(r, l->ea, l->bytes, list, 0);'),
    'list-copy-at-start': (RUN, '        const uint32_t list_ls = l->ls + l->limit - l->bytes;', '        const uint32_t list_ls = l->ls;'),
    'zero-size-element-advances': ('runtime/spu/wwsjm/wwsjm_core.c', '        if (!word)\n            continue;\n', ''),
    'window-top-3C000': (RUN, '    WJ_LS_HIGH = 0x3E000, ', '    WJ_LS_HIGH = 0x3C000, '),
    'tag-per-call': (RUN, '        while (i < r->tag_n && (r->tag_of[i].set != set || r->tag_of[i].buf != buf)) i++;',
                     '        i = r->tag_n;'),
    'tag-per-set': (RUN, '        while (i < r->tag_n && (r->tag_of[i].set != set || r->tag_of[i].buf != buf)) i++;',
                    '        while (i < r->tag_n && r->tag_of[i].set != set) i++;'),
    'overlap-rule-off': (RUN, '            if (end > list_ls + 8u * (k + 1)) return WWSJM_E_GATHER;\n', ''),
    'overlap-refused': (RUN, '            *overlap = 1;\n', '            return WWSJM_E_GATHER;\n'),
    # refusals before a claim withdraw the implementation (mode 1) or stop (check)
    'fallback-in-check-mode': (RUN, '    r.fallback_ok = !r.check && a->lifted_available;', '    r.fallback_ok = a->lifted_available;'),
    'withdrawn-still-native': ('runtime/spu/spurs_policy.c',
                               '    if (native && entry && spurs_native_pm_withdrawn(native)) native = NULL;\n', ''),
    'preflight-gather-unchecked': (RUN, '        if (gs != WWSJM_OK) return wj_refuse(r, "gather list outside the contract", l->ea, gs);\n', ''),
    'withdraw-exit-skipped': (RUN, '            if (r.withdraw) goto withdrawn;\n            if (r.stop) break;', '            if (r.stop) break;'),
    'stack-bytes-zero': (RUN, 'spurs_native_pm_enter_job(c, entry, WJ_STACK, WJ_STACK_BYTES, WJ_CTX_LS, 0)',
                         'spurs_native_pm_enter_job(c, entry, WJ_STACK, 0, WJ_CTX_LS, 0)'),
    'stack-bytes-too-few': (RUN, 'spurs_native_pm_enter_job(c, entry, WJ_STACK, WJ_STACK_BYTES, WJ_CTX_LS, 0)',
                            'spurs_native_pm_enter_job(c, entry, WJ_STACK, 0x80, WJ_CTX_LS, 0)'),
    'stack-reserved-overlap': (RUN, '    WJ_CTX_LS = 0x1330, ', '    WJ_CTX_LS = 0x3F000, '),
}


# Breaks of the native run the shadow comparison must report as mismatches.
SHADOW_SEES = ('list-copy-missing', 'flag-poll-write-dropped', 'M4-reservation-loss-ignored', 'retire-drops-held-job', 'decrement-skipped', 'wake-skipped',
               'M8-userdata-at-portion', 'module-never-reloaded', 'tags-kept-across-jobs', 'finish-claims-nothing',
               'context-array-dropped')


def build(tmp: Path, name: str, mutant=None) -> Path:
    shadow = tmp / f'{name}-src'
    shadow.mkdir()
    sources = {u: SPU / u for u in UNITS}
    incs = []
    if mutant:
        rel, old, new = mutant
        src = ROOT / rel
        text = src.read_text()
        assert text.count(old) == 1, f'{name}: mutant anchor not unique in {rel}'
        # the run loop is an include of spurs_policy.c: shadow the include chain
        (shadow / 'wwsjm').mkdir()
        for f in ('wwsjm_core.c', 'wwsjm_core.h', 'wwsjm_run.inc', 'wwsjm_shadow.inc'):
            shutil.copy(SPU / 'wwsjm' / f, shadow / 'wwsjm' / f)
        shutil.copy(SPU / 'spurs_native_pm.inc', shadow / 'spurs_native_pm.inc')
        shutil.copy(SPU / 'spurs_policy.c', shadow / 'spurs_policy.c')
        sources['spurs_policy.c'] = shadow / 'spurs_policy.c'
        # the mutated file replaces its shadow copy (the run loop's chain, or the policy runner)
        dest = shadow / 'wwsjm' / src.name if src.parent.name == 'wwsjm' else shadow / src.name
        assert dest.exists(), f'{name}: {rel} is not shadowed by this fixture'
        dest.write_text(text.replace(old, new))
    out = tmp / name
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-O2', '-UNDEBUG', '-w', '-DWWSJM_TEST_HOOKS',
                    '-ffunction-sections', '-fdata-sections',
                    '-Wl,-dead_strip' if platform.system() == 'Darwin' else '-Wl,--gc-sections',
                    '-I' + str(shadow), '-I' + str(ROOT / 'include'), '-I' + str(SPU), '-I' + str(ROOT / 'libs/spurs'),
                    '-I' + str(ROOT / 'runtime/platform'),
                    str(ROOT / 'tests/test_wwsjm_run.c'), str(ROOT / 'libs/spurs/spurs_taskset.c'),
                    *[str(p) for p in sources.values()],
                    str(ROOT / 'runtime/platform/win32_compat.c'), str(ROOT / 'runtime/diagnostics/job_io_recorder.c'),
                    '-pthread', '-lm', '-o', str(out)], check=True)
    return out


def run(binary: Path, args, env=None):
    r = subprocess.run([str(binary), *args], env=dict(BASE_ENV, **(env or {})), capture_output=True, text=True,
                       timeout=60)
    line = [l for l in r.stdout.splitlines() if l.startswith('result ')]
    if r.returncode != 0 or not line:
        raise AssertionError(f'{args} {env}: rc={r.returncode}\n{r.stdout}\n{r.stderr[-3000:]}')
    return dict(f.split('=', 1) for f in line[0].split()[1:]), r.stderr


def check(binary: Path) -> list[str]:
    fails = []

    def expect(cond, msg):
        if not cond:
            fails.append(msg)

    r, err = run(binary, ['unset'])
    expect(r['ran'] == '0' and r['consults'] == '0' and int(r['lifted']) > 0 and '[wwsjm]' not in err
           and '[spurs-native-pm]' not in err, f'unset: not inert: {r} {err[-300:]}')
    r, err = run(binary, ['native'], {'PS3RECOMP_SPURS_NATIVE_PM': '1'})
    expect('wid=3 runs native wwsjm-fixture' in err, f'native: no selection line: {err[-400:]}')
    for mode in ('1', 'check'):
        r, err = run(binary, ['native'], {'PS3RECOMP_SPURS_NATIVE_PM': mode})
        want = dict(done='1', jobs='73', ran='73', dup='0', missing='0', bad_out='0', regs='0', ctx='0', ud='0',
                    module='0', gather='0', desc='0', tag='0', finish='0', violations='0', lifted='0', current='1',
                    n0='43', s0='43', n1='77', s1='77', lanes_busy='0', gate='0', switches='FFFE', lowls='0', irq='0', stack='0', listcopy='0', overlap='0', race='12', stalls='0', lost_kicks='0',
                    flag_ready='1')
        for k, v in want.items():
            expect(r.get(k) == v, f'native {mode}: {k}={r.get(k)} expected {v}')
        expect(int(r.get('finish_jobs', 0)) > 0, f'native {mode}: finish never claimed a next job: {r}')
        stats = [l for l in err.splitlines() if l.startswith('[wwsjm] runs=')]
        expect(bool(stats), f'native {mode}: no [wwsjm] counters')
        if stats:
            s = dict(f.split('=', 1) for f in stats[-1].split()[1:])
            expect(s.get('jobs') == '73' and s.get('decrements') == '8' and s.get('wakes') == '1' and
                   int(s.get('resident_skips', 0)) > 0 and s.get('retires') == '73' and
                   int(s.get('putllc_retries', 0)) > 0,
                   f'native {mode}: counters {s}')
            # the in-run flag poll is followed by ready := 8 (6.1, U19; flag_ready
            # above); the race entries' kicks are never lost (spec 16, R12:
            # stalls=0 above). The second workload runs on one lane at a time, so
            # the flag raised inside its job is always taken by the poll inside
            # finish, never by another lane's entry.
            expect(s.get('flag_polls') == '1' and s.get('flag_entries') == '0',
                   f'native {mode}: the in-run flag: {s}')
            expect(s.get('gather_overlaps') == '73', f'native {mode}: gathers into the list copy: {s}')
        # every one of the 8 in-window publications whose kick the lane then
        # overwrote with ready := 0 was followed by its verify (R12)
        expect(int(r.get('verified_kicks', 0)) >= 1, f'native {mode}: no kick was overwritten and verified: {r}')
        expect('FATAL' not in err, f'native {mode}: {err[-600:]}')
    # the SPURS latency switches (runtime/spu/spurs_latency.h): inert when unset;
    # with the statistics, the worker spin, the poll wake, the same-value ready
    # skip and self-dispatch all on, the contract and the list's end state are
    # exactly as above, and the statistics account for every job.
    r, err = run(binary, ['native'], {'PS3RECOMP_SPURS_NATIVE_PM': '1'})
    expect('[spurs-lat]' not in err, f'latency unset: not inert: {err[-300:]}')
    lat_env = {'SPURS_JOB_LATENCY_STATS': '1', 'SPURS_WORKER_SPIN_US': '300', 'SPURS_WORKER_SPIN_PPU': '1',
               'SPURS_POLL_WAKE': '1', 'SPURS_READY_SKIP_SAME': '1'}
    for mode, extra in (('1', {}), ('check', {}), ('1', {'SPURS_SELF_DISPATCH': '1'}), ('1', {'SPURS_JOB_FAST': '1'}),
                        ('check', {'SPURS_JOB_FAST': '1'})):
        r, err = run(binary, ['native'], dict({'PS3RECOMP_SPURS_NATIVE_PM': mode}, **lat_env, **extra))
        want = dict(done='1', jobs='73', ran='73', dup='0', missing='0', bad_out='0', regs='0', ctx='0', ud='0',
                    module='0', gather='0', desc='0', tag='0', finish='0', violations='0', lifted='0', current='1',
                    n0='43', s0='43', n1='77', s1='77', lanes_busy='0', gate='0', switches='FFFE', stalls='0',
                    lost_kicks='0', flag_ready='1')
        for k, v in want.items():
            expect(r.get(k) == v, f'latency {mode} {extra}: {k}={r.get(k)} expected {v}')
        lines = [l for l in err.splitlines() if l.startswith('[spurs-lat]')]
        def metric(name):
            n = 0
            for l in lines:
                m = re.match(r'\[spurs-lat\]\s+' + re.escape(name) + r'\s+us n=(\d+)', l)
                if m:
                    n += int(m.group(1))
            return n
        mods = {}
        for l in lines:
            m = re.match(r'\[spurs-lat\]\s+module (0x[0-9A-F]+) bytes=\d+ jobs=(\d+)', l)
            if m:
                mods[m.group(1)] = mods.get(m.group(1), 0) + int(m.group(2))
        skipped = sum(int(m.group(1)) for l in lines for m in [re.search(r'ready_skipped=(\d+)', l)] if m)
        expect(metric('job-run') == 73 and metric('job-stage') == 73 and metric('job-retire') == 73,
               f'latency {mode} {extra}: jobs not all timed: {lines[:20]}')
        expect(metric('gate-open->claim') >= 1 and metric('pm-run') >= 1 and metric('ppu-wait') == 1 and
               metric('wait-after-retire') == 1,
               f'latency {mode} {extra}: gate, run or wait missing: {lines[:20]}')
        expect(mods == {'0x00800000': mods.get('0x00800000', 0), '0x00810000': mods.get('0x00810000', 0)} and
               sum(mods.values()) == 73 and all(mods.values()), f'latency {mode} {extra}: modules {mods}')
        expect(any(re.search(r'ppu-site tid=1 lr=0x00012340 waits=1 .* after: 0x008[01]0000\(1\)', l) for l in lines),
               f'latency {mode} {extra}: no PPU wait site: {lines}')
        expect(skipped > 0, f'latency {mode} {extra}: no same-value ready store skipped')
        expect('FATAL' not in err, f'latency {mode} {extra}: {err[-600:]}')
    # SPURS_SKIP_JOB_MODULES (lab A/B only): every job of the named module is
    # claimed, finished, retired and has its decrements and wakes published as
    # if it had run, but its code never runs and its output is never written;
    # every other job runs as before, and the lists end exactly as before.
    for mode in ('1', 'check'):
        r, err = run(binary, ['native-skip'], {'PS3RECOMP_SPURS_NATIVE_PM': mode})
        n_skip = int(r.get('skip_expected', 0))
        expect(n_skip > 0 and r.get('missing') == str(n_skip) and int(r.get('ran', 0)) == 73 - n_skip,
               f'skip {mode}: skipped jobs ran or others did not: {r}')
        want = dict(done='1', jobs='73', dup='0', bad_out='0', regs='0', ctx='0', ud='0', module='0', gather='0',
                    desc='0', tag='0', finish='0', violations='0', current='1', n0='43', s0='43', n1='77', s1='77',
                    lanes_busy='0', gate='0', switches='FFFE', stalls='0', lost_kicks='0', flag_ready='1')
        for k, v in want.items():
            expect(r.get(k) == v, f'skip {mode}: {k}={r.get(k)} expected {v}')
        stats = [l for l in err.splitlines() if l.startswith('[wwsjm] runs=')]
        s = dict(f.split('=', 1) for f in stats[-1].split()[1:]) if stats else {}
        expect(s.get('jobs') == '73' and s.get('retires') == '73' and s.get('decrements') == '8' and
               s.get('wakes') == '1' and s.get('skipped') == str(n_skip),
               f'skip {mode}: counters {s}')
        expect('SPURS_SKIP_JOB_MODULES: jobs of 1 module are finished without running' in err and
               'skipped module 0x00800000' in err and 'first job of module 0x00800000' in err and 'FATAL' not in err,
               f'skip {mode}: log {err[-600:]}')
    # without the switch nothing is skipped (the native arms above: skipped=0)
    r, err = run(binary, ['native'], {'PS3RECOMP_SPURS_NATIVE_PM': '1'})
    stats = [l for l in err.splitlines() if l.startswith('[wwsjm] runs=')]
    expect(bool(stats) and 'skipped=0' in stats[-1] and 'SPURS_SKIP_JOB_MODULES' not in err,
           f'unset skip: {stats[-1:]}')
    # =list skips nothing and names the fixture's two modules, once each
    r, err = run(binary, ['native'], {'PS3RECOMP_SPURS_NATIVE_PM': '1', 'SPURS_SKIP_JOB_MODULES': 'list'})
    named = [l for l in err.splitlines() if l.startswith('[wwsjm] job module 0x')]
    expect(r.get('done') == '1' and r.get('ran') == '73' and len(named) == 2 and
           any('0x00800000' in l for l in named) and any('0x00810000' in l for l in named),
           f'list skip: {r.get("ran")} ran, named {named}')
    # the lifted module ignores the switch, and says so
    r, err = run(binary, ['unset'], {'SPURS_SKIP_JOB_MODULES': '0x800000', 'PS3RECOMP_SPURS_NATIVE_PM': 'shadow'})
    expect('SPURS_SKIP_JOB_MODULES=0x800000 ignored' in err, f'shadow skip: not reported: {err[-400:]}')
    # a gather element that overwrites a list entry not yet consumed (spec 18.1)
    # is refused before its job is claimed: `check` stops the process; `1`
    # withdraws the implementation with nothing held (no lane marker, N at the
    # refused job, every earlier job retired) and the lifted module is
    # dispatched instead, on a fresh context. Job 0 is refused at a lane's
    # first claim; job 5 typically inside finish, while job 4 still runs.
    for mode, bad, ran, n0 in (('check', '1', None, None), ('1', '1', '0', '1'), ('1', '6', '5', '6')):
        rb = subprocess.run([str(binary), 'native'], env=dict(BASE_ENV, PS3RECOMP_SPURS_NATIVE_PM=mode,
                                                              WWSJM_FIXTURE_BAD_GATHER=bad),
                            capture_output=True, text=True, timeout=60)
        if mode == 'check':
            expect(rb.returncode == 86 and 'FATAL gather list outside the contract' in rb.stderr and
                   'refused gather list' in rb.stderr,
                   f'check: an illegal overlap was not refused: rc={rb.returncode} {rb.stderr[-300:]}')
            continue
        line = [l for l in rb.stdout.splitlines() if l.startswith('result ')]
        r = dict(f.split('=', 1) for f in line[0].split()[1:]) if line else {}
        stats = [l for l in rb.stderr.splitlines() if l.startswith('[wwsjm] runs=')]
        st = dict(f.split('=', 1) for f in stats[-1].split()[1:]) if stats else {}
        expect(rb.returncode == 0 and r.get('ran') == ran and r.get('n0') == n0 and r.get('lanes_busy') == '0' and
               r.get('dup') == '0' and r.get('bad_out') == '0' and int(r.get('lifted', 0)) > 0 and
               st.get('retires') == ran and int(st.get('withdrawals', 0)) >= 1,
               f'withdraw at job {int(bad) - 1}: rc={rb.returncode} {r} {st} {rb.stderr[-600:]}')
        expect(rb.stderr.count('wwsjm-fixture WITHDRAWN: gather list outside the contract') == 1 and
               'FATAL' not in rb.stderr and 'now runs the lifted policy module' in rb.stderr,
               f'withdraw at job {int(bad) - 1}: log {rb.stderr[-600:]}')
    # a job that halts: check mode names it as claimed and unretired, and the halt
    # reaches the run's bracket (no FATAL)
    rh = subprocess.run([str(binary), 'native'], env=dict(BASE_ENV, PS3RECOMP_SPURS_NATIVE_PM='check', WWSJM_FIXTURE_JOB_HALT='1',
                                                          WWSJM_FIXTURE_NO_BREAKER='1'),
                        capture_output=True, text=True, timeout=60)
    expect('check: job 0:0x0002' in rh.stderr and 'stays claimed and unretired' in rh.stderr and 'FATAL' not in rh.stderr,
           f'a halted job was not named: rc={rh.returncode} {rh.stderr[-400:]}')
    # the interrupt vector's target halts loudly
    ri = subprocess.run([str(binary), 'native-irq'], env=dict(BASE_ENV, PS3RECOMP_SPURS_NATIVE_PM='1'),
                        capture_output=True, text=True, timeout=60)
    expect(ri.returncode != 0 and 'FATAL SPU interrupt vector entered' in ri.stderr,
           f'interrupt vector target did not halt loudly: rc={ri.returncode} {ri.stderr[-400:]}')
    # the shadow comparison, fed the native runs' own events: every run identical,
    # also with the short dispatch entry requested (it must yield to the comparison:
    # the recorder that feeds it sees every branch)
    for mode, extra in (('1', {}), ('check', {}),
                        ('1', {'PS3RECOMP_SPU_IB_FAST': '1', 'SPU_DISPATCH_CACHE': '1'})):
        r, err = run(binary, ['native'], dict(extra, PS3RECOMP_SPURS_NATIVE_PM=mode, PS3RECOMP_SPURS_NATIVE_PM_SELF_SHADOW='1'))
        if extra:
            expect('PS3RECOMP_SPU_IB_FAST=1 ignored: a native policy-module shadow comparison is on' in err,
                   f'self-shadow with IB_FAST: the short entry did not yield: {err[-400:]}')
        expect(r.get('done') == '1' and r.get('dup') == '0', f'self-shadow {mode}: {r}')
        sh = shadow_summary(err)
        expect(sh is not None and sh['mismatches'] == 0 and sh['unverifiable'] == 0 and sh['runs'] > 0 and
               sh['identical'] == sh['runs'] and all(sh['ok'].get(c, 0) > 0 for c in SHADOW_CLASSES),
               f'self-shadow {mode}: {sh} {err[-800:]}')
    return fails


SHADOW_CLASSES = ('claim', 'retire', 'stop', 'decrement', 'wake', 'ready', 'plan', 'load', 'load_skip', 'gather',
                  'context', 'userdata', 'getbuf', 'release', 'finish')


def shadow_summary(err: str):
    lines = [l for l in err.splitlines() if l.startswith('[wwsjm-shadow] runs=')]
    if not lines:
        return None
    l = lines[-1]
    head = dict(f.split('=', 1) for f in l.split(' ok{')[0].split()[1:])
    ok = dict(f.split('=', 1) for f in l.split(' ok{')[1].split('}')[0].split())
    tail = dict(f.split('=', 1) for f in l.rsplit('}', 1)[1].split())
    return dict(runs=int(head['runs']), identical=int(head['identical']), ok={k: int(v) for k, v in ok.items()},
                mismatches=int(tail['mismatches']), unverifiable=int(tail['unverifiable']))


def shadow_detects(binary: Path, attempts: int = 5) -> bool:
    """A broken native run, fed to the shadow comparison, must show mismatches.
    Some breaks only show when a race goes one way (the in-run flag can be taken
    by a dispatch's entry instead of the finish poll), so a few runs are tried."""
    for _ in range(attempts):
        try:
            r, err = run(binary, ['native'], {'PS3RECOMP_SPURS_NATIVE_PM': '1', 'PS3RECOMP_SPURS_NATIVE_PM_SELF_SHADOW': '1'})
        except AssertionError as e:
            err = str(e)
        sh = shadow_summary(err)
        if sh is not None and sh['mismatches'] > 0:
            return True
    return False


def judge(tmp: Path, name: str, m) -> tuple[list[str], list[str]]:
    """One mutant: its report lines and the names it failed under."""
    try:
        binary = build(tmp, f'mutant-{name}', m)
    except AssertionError as e:          # a stale anchor is a broken test, not a catch
        return [f'[FAIL] mutant {name}: {e}'], [name]
    except subprocess.SubprocessError:   # refused at compile time (a static assertion)
        return [f'[PASS] mutant {name} caught (does not compile)'], []
    try:
        caught = bool(check(binary))
    except (AssertionError, subprocess.SubprocessError):
        caught = True
    lines = [f"[{'PASS' if caught else 'FAIL'}] mutant {name} {'caught' if caught else 'NOT caught'}"]
    bad = [] if caught else [name]
    # the shadow comparison must see the same break on its own
    if name in SHADOW_SEES:
        seen = shadow_detects(binary)
        lines.append(f"[{'PASS' if seen else 'FAIL'}] mutant {name} {'seen' if seen else 'NOT seen'} by the shadow comparison")
        if not seen:
            bad.append(name + ' (shadow)')
    return lines, bad


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument('--mutants', action='store_true')
    a = ap.parse_args()
    with tempfile.TemporaryDirectory(prefix='wwsjm-run-') as t:
        tmp = Path(t)
        fails = check(build(tmp, 'fixture'))
        for f in fails:
            print('FAIL:', f)
        if fails:
            return 1
        print('PASS: native WWS job manager run loop: inert when unset; 73 jobs on two workloads, gates, a wake, a switch, lost reservations, '
              'non-power-of-two wrap, concurrent publication and late headers, an in-run flag, variable reserves; contract held on five '
              'lanes (1 and check)')
        if a.mutants:
            # Each mutant builds and runs in a folder of its own, so they are judged in parallel
            # (WWSJM_MUTANT_JOBS, default half the CPUs) and reported in their listed order.
            jobs = int(os.environ.get('WWSJM_MUTANT_JOBS') or max(1, (os.cpu_count() or 2) // 2))
            with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
                verdicts = list(pool.map(lambda item: judge(tmp, *item), MUTANTS.items()))
            bad = []
            for lines, failed in verdicts:
                print(*lines, sep='\n')
                bad += failed
            if bad:
                return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
