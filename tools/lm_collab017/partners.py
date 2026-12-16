"""Studio recordings over real native UDP and the public browser client."""
from __future__ import annotations

import argparse
import contextlib
import hashlib
import json
from pathlib import Path
import sys
import time
import traceback

from partner_audio import PLUGIN_HZ, inspect_take
from run import (BrowserPool, Native, ROOT, VOICE_NAMES, WebGuest, load_capture,
                 local_server, wait_for, write_json)
from telemetry import lower_priority, priority_job, redact_text

PROBE = ROOT/'build/vs2022/LiveMixCollabProbe_artefacts/Release/LiveMixCollabProbe.exe'
OLD = Path('C:/Users/claude/tools/claude_harness/lm_partner/old_probe/LiveMixCollabProbe.exe')
CASES = ('P2', 'BOTH', 'P3', 'P3CHURN', 'P3RELAY', 'WEB', 'OLD', 'LEAVE', 'RESTART')
NICK = {name.removeprefix('R9-'): name for name in VOICE_NAMES}
RECORD = {'P2': {'H': ['N1']}, 'BOTH': {'H': ['N1'], 'N1': ['H']},
          'P3CHURN': {'H': ['N1'], 'N1': ['H']}, 'P3RELAY': {'N1': ['N2']},
          'P3': {'H': ['N1', 'N2'], 'N1': ['N2']}, 'WEB': {'H': ['Web'], 'N1': ['Web']},
          'RESTART': {'H': ['N1']}, 'LEAVE': {'H': ['N1']}}


def command(native, action, **fields):
    s = native.command(action, **fields)
    if not s['commandOk']:
        raise RuntimeError(f"{action} {fields} rejected: {s['studio']}")
    return s


def track(s, nick):
    found = [t for t in s['studio'].get('tracks', []) if t.get('nick') == nick]
    if len(found) > 1:
        raise ValueError(f'ambiguous Studio track {nick}')
    return found[0] if found else {}


def wait_track(native, nick, predicate, message):
    def current():
        t = track(native.status(), nick)
        return t if t and predicate(t) else None
    return wait_for(current, 12, f'{nick} {message}')


def arm(native, names, mic=False):
    command(native, 'studioOpen')
    if mic:
        command(native, 'studioMic', on=True)
    for nick in names:
        wait_track(native, nick, lambda t: t['canArm'], 'not armable')
        command(native, 'studioArm', nick=nick, on=True)
    for nick in names:
        wait_track(native, nick, lambda t: t['readyToRecord'] and t['armed'], 'not ready to record')


def room(args, folder, api, nodes, count, old=None, web=False):
    folder.mkdir(exist_ok=True)
    code = ''
    for i, role in enumerate(('H', 'N1', 'N2')[:count]):
        nodes[role] = Native(args.old_probe if role == old else args.probe, folder/role, api,
                             voice=i, host=i == 0, code=code, web=web and not i, seconds=120,
                             rate=args.device_rate, wire=args.wire_rate, block=args.block,
                             loopback=not args.lan, no_upnp=True)
        if i:
            nodes[role].ready()
        else:
            code = wait_for(lambda: nodes['H'].status()['session']['code'], 40, 'room code')
    for p in nodes.values():
        p.ready(count)
    return code


def close_all(nodes, result):
    for name, p in reversed(list(nodes.items())):
        try:
            p.close()
            if isinstance(p, Native) and p.result.get('exit') != 0:
                raise RuntimeError(f"exit {p.process.returncode}: {p.result.get('error')}")
        except Exception as e:
            result.setdefault('cleanupErrors', []).append(f'{name}: {e}')


def legacy_runs(args, folder, api, result):
    result['rooms'] = []
    for old, listener, source, count in [('N1', 'H', 'N1', 2), ('H', 'N1', 'N2', 3)]:
        nodes = {}
        sub = folder/('old-' + old)
        row = {'old': old, 'recorder': listener, 'source': source}
        result['rooms'].append(row)
        try:
            room(args, sub, api, nodes, count, old=old)
            p = nodes[listener]
            command(p, 'studioOpen')
            nick = NICK[source]
            before = wait_track(p, nick, lambda t: t['status'] not in
                                ('checkingSupport', 'disconnected', 'absent'), 'support result')
            attempt = p.command('studioArm', nick=nick, on=True)
            after = track(attempt, nick)
            # StudioTrackHeaders.cpp maps both of the direct-peer states to
            # the same "update participant" text. The host warning is distinct.
            expected = ['hostUpdateRequired'] if old == 'H' else ['updateRequired', 'unsupportedLegacy']
            row.update(expected=expected, before=before, after=after, session=attempt['session'],
                       raw=attempt['raw'], refused=not attempt['commandOk'])
            row['ok'] = (before['status'] in expected and after['status'] in expected
                         and not before['canArm'] and row['refused'] and not after['armRequested']
                         and not attempt['raw']['received'] and attempt['session']['state'] == 5)
            command(p, 'studioClose')
        except Exception as e:
            row.update(error=redact_text(str(e)), ok=False)
        finally:
            close_all(nodes, result)
    result['checks'] = {'old-' + r['old']: r['ok'] for r in result['rooms']}


def packet_checks(name, states, result):
    raw = {role: s['raw'] for role, s in states.items()}
    ids = {role: s['session']['selfId'] for role, s in states.items()}
    checks = result['checks']
    result['ids'] = ids
    result['packets'] = raw
    # After all requests have stopped, compare codec paths with the real
    # transport. RawStats resets at leave, the probe paths span the process.
    for role, stats in raw.items():
        if name == 'LEAVE' and role == 'N1':
            continue
        # Decoding precedes the epoch/lease check. An obsolete datagram may
        # arrive after the device reopens or a subscription stops.
        decoded = sum(p['decoded'] for p in stats['paths'])
        stats['notAccepted'] = decoded - stats['received']
        checks[role + ' counters'] = (sum(p['encoded'] for p in stats['paths']) == stats['sent']
                                     and 0 <= stats['delivered'] <= stats['received'] <= decoded)
    if name == 'WEB':
        checks['web tap'] = all(not s['paths'] and not s['sent'] and not s['received'] for s in raw.values())
        return
    if name == 'LEAVE':
        sent = sum(p['encoded'] for p in raw['N1']['paths'])
        received = sum(p['decoded'] for p in raw['H']['paths'])
        checks['upload before departure'] = result['beforeLeave']['sent'] > 0 and sent == received
        return
    # Observe every actual origin/subscriber pair. Forwarded uploads count
    # only once at N2, whereas H emits a downlink just for N1.
    for listener, sources in RECORD[name].items():
        for source in sources:
            sent = sum(p['encoded'] for p in raw[source]['paths']
                       if p['origin'] == ids[source] and ids[listener] in p['requesters'])
            received = sum(p['decoded'] for p in raw[listener]['paths']
                           if p['origin'] == ids[source] and ids[listener] in p['requesters'])
            checks[f'{source} to {listener}'] = sent > 0 and received > 0
    if name == 'P3':
        h, a, b = raw['H'], raw['N1'], raw['N2']
        both = sum(p['encoded'] for p in b['paths'] if set(p['requesters']) == {ids['H'], ids['N1']})
        checks['one shared upload'] = both >= 400*4 and b['sent'] < 2*both
        checks['only requested deliveries'] = (
            b['received'] == b['delivered'] == sum(p['decoded'] for p in b['paths']) == 0
            and a['received'] == a['delivered'] > 0
            and all(p['origin'] == ids['N2'] and p['requesters'] == [ids['N1']]
                    for p in a['paths'] if p['decoded'])
            and h['relayed'] == sum(p['decoded'] for p in a['paths'])
            and sum(p['decoded'] for p in h['paths']) == a['sent'] + b['sent']
            and h['delivered'] > 0)
    elif name == 'P3CHURN':
        # Codec paths span both connections even though transport totals reset on leave.
        checks['third stays idle'] = not raw['N2']['paths']
    elif name == 'P3RELAY':
        h = raw['H']
        checks['relay only'] = (h['delivered'] == 0 and h['sent'] == h['relayed'] > 0
                                and all(p['origin'] == ids['N2'] and p['requesters'] == [ids['N1']]
                                        for p in h['paths']))
    elif name == 'P2':
        checks['lossless UDP'] = (raw['N1']['sent'] == sum(p['decoded'] for p in raw['H']['paths'])
                                  and raw['H']['received'] == raw['H']['delivered'] > 0)


def roster_changes(nodes, code, result):
    name, checks, start = result['name'], result['checks'], result['start']

    def checkpoint(stage, before):
        marks = result[stage] = {r: nodes[r].mark() for r in start}
        for role, (source,) in RECORD[name].items():
            initial = track(start[role], NICK[source])
            current = track(marks[role], NICK[source])
            advanced = marks[role]['session']['rosterRevision'] > before[role]['session']['rosterRevision']
            checks[f'{role} {stage}'] = (advanced and marks[role]['studio']['recording'] and current['armed']
                                         and all(current[k] == initial[k] for k in
                                                 ('id', 'connection', 'streamEpoch', 'handle', 'wireRequest')))
        return marks

    before = start
    third = nodes['N2'] if name == 'P3CHURN' else nodes['H']
    if name == 'P3CHURN':
        original = third.status()['session']['selfId']
        time.sleep(2)
        command(third, 'leave')
        for role in start:
            nodes[role].ready(2)
        away = checkpoint('away', start)
        time.sleep(2)
        command(third, 'join', code=code)
        for p in nodes.values():
            p.ready(3)
        before = checkpoint('back', away)
        checks['new participant'] = original != third.status()['session']['selfId']

    # In a three-person relay the host is the only other microphone.
    participant = third.status()['session']['selfId']
    def epoch(state):
        return next(p['streamEpoch'] for p in state['session']['people'] if p['id'] == participant)

    time.sleep(2.5)
    command(third, 'reopen', rate=44100)
    wait_for(lambda: all(epoch(nodes[r].status()) > epoch(before[r]) for r in start), 12, 'third device restart')
    checkpoint('reopened', before)
    time.sleep(2.5)


def measure(args, pool, folder, api, name, result):
    nodes = {}
    plan = RECORD[name]
    microphones = name in ('P2', 'LEAVE', 'RESTART')
    tones = {source for sources in plan.values() for source in sources if source != 'Web'}
    checks = result['checks']
    try:
        code = room(args, folder, api, nodes, 3 if name in ('P3', 'P3CHURN', 'P3RELAY') else 2, web=name == 'WEB')
        if name == 'WEB':
            invite_path = nodes['H'].output/'invite.txt'
            invite = wait_for(lambda: invite_path.read_text(encoding='utf-8-sig') if invite_path.is_file() else '',
                              30, 'web invitation')
            nodes['Web'] = WebGuest(pool, folder/'Web', api, invite)
            for key in ('H', 'N1'):
                nodes[key].ready(3)
        for role in sorted(tones):
            command(nodes[role], 'tone', hz=PLUGIN_HZ)
        # Match run.py's settling interval. With --immediate the first
        # one-second playout measurement can change the target during a take.
        if not args.immediate:
            time.sleep(3)
        natives = {k: v for k, v in nodes.items() if k != 'Web'}
        result['beforeArm'] = {r: p.mark()['raw'] for r, p in natives.items()}
        checks['idle before arm'] = all(not s['sending'] and not s['sent'] for s in result['beforeArm'].values())
        for role, sources in plan.items():
            arm(nodes[role], [NICK[s] for s in sources], microphones)
        start = result['start'] = {r: command(nodes[r], 'studioRecord') for r in plan}
        seconds = 20 if name == 'P2' else 5
        if name in ('P3CHURN', 'P3RELAY'):
            roster_changes(nodes, code, result)
        elif name in ('LEAVE', 'RESTART'):
            time.sleep(2.5)
            guest, host, nick = nodes['N1'], nodes['H'], NICK['N1']
            initial = track(start['H'], nick)
            if name == 'LEAVE':
                result['beforeLeave'] = guest.mark()['raw']
                guest.command('leave')
                off = result['departure'] = wait_track(host, nick, lambda t: t['status'] == 'disconnected', 'departure')
                checks['disconnected'] = not off['armed'] and not off['armRequested']
            else:
                result['reopen'] = command(guest, 'reopen', rate=44100)
                after = result['recovered'] = wait_track(host, nick, lambda t:
                    t['streamEpoch'] != initial['streamEpoch'] and t['readyToRecord'], 'new epoch')
                checks['recovered'] = (after['connection'] == initial['connection'] and
                                       after['handle'] == initial['handle'] and
                                       after['wireRequest'] != initial['wireRequest'])
            checks['take continues'] = host.mark()['studio']['recording']
            time.sleep(2.5)
        else:
            time.sleep(seconds)
        end = result['end'] = {r: command(nodes[r], 'studioStop') for r in plan}
        if name == 'LEAVE':
            guest.command('join', code=code)
            host.ready(2)
            rejoin = result['rejoined'] = wait_track(host, nick, lambda t: t['canArm'], 'rejoin')
            checks['rebound unarmed'] = (rejoin['id'] == initial['id'] and not rejoin['armRequested']
                                          and not rejoin['armed'] and rejoin['connection'] != initial['connection'])
        if name == 'RESTART':
            command(guest, 'reopen', rate=44100)
            same = result['sameRate'] = wait_track(host, nick, lambda t:
                t['streamEpoch'] != after['streamEpoch'] and t['readyToRecord'], 'same-rate epoch')
            checks['same-rate restart'] = same['handle'] == after['handle']
        result['whileArmed'] = {r: p.mark()['raw'] for r, p in natives.items()}
        if name != 'LEAVE':
            checks['active sources'] = {r for r, stats in result['whileArmed'].items() if stats['sending']} == tones
        stopped = time.monotonic()
        for role, sources in plan.items():
            if name == 'BOTH':
                for source in sources:
                    command(nodes[role], 'studioArm', nick=NICK[source], on=False)
            else:
                command(nodes[role], 'studioClose')
        wait_for(lambda: all(not p.status()['raw']['sending'] for p in natives.values()), 2, 'raw stop')
        result['stopMs'] = round(1000*(time.monotonic()-stopped))
        quiet = {r: p.mark()['raw']['sent'] for r, p in natives.items()}
        time.sleep(1)
        final = {r: p.mark() for r, p in natives.items()}
        checks['idle after stop'] = (result['stopMs'] <= 2000 and
                                     all(not s['raw']['sending'] and s['raw']['sent'] == quiet[r]
                                         for r, s in final.items()))
        packet_checks(name, final, result)
        if name == 'BOTH':
            for role in plan:
                command(nodes[role], 'studioClose')
    finally:
        close_all(nodes, result)
    result['takes'] = {}
    for role, sources in plan.items():
        expected = {NICK[s]: VOICE_NAMES[NICK[s]] for s in sources}
        if microphones:
            expected[''] = VOICE_NAMES[NICK[role]]
        _, capture = load_capture(folder/role)
        take = inspect_take(name, end[role]['studio']['files'], expected, seconds, capture,
                            start[role], end[role], [NICK[s] for s in sources if s in tones])
        result['takes'][role] = take
        checks[role + ' take'] = take['ok']
        for f in take['files']:
            if f['partner']:
                f['playoutDelta'] = loss_delta(start[role], end[role], f['nick'])
                if name == 'P2':
                    checks['zero loss'] = not any(f['playoutDelta'].values())
                if name in ('P3CHURN', 'P3RELAY'):
                    # The two sine channels can cross zero together for one sample.
                    checks[role + ' continuous WAV'] = f['longestZeros'] <= 1 and not any(f['playoutDelta'].values())


def loss_delta(start, end, nick):
    # Playback counters include buffering before the first valid raw packet.
    # The take has its own counters for every written frame.
    before, after = track(start, nick), track(end, nick)
    return {k: after[k] - before[k] for k in ('missingFrames', 'latePackets')}


def run_case(args, pool, api, name):
    folder = args.output/name
    folder.mkdir()
    result = {'name': name, 'ok': False, 'status': 'failed', 'checks': {}}
    try:
        if name == 'OLD':
            legacy_runs(args, folder, api, result)
        else:
            measure(args, pool, folder, api, name, result)
        result['ok'] = bool(result['checks']) and all(result['checks'].values()) and not result.get('cleanupErrors')
        result['status'] = 'passed' if result['ok'] else 'failed'
    except Exception as e:
        result['error'] = redact_text(f'{type(e).__name__}: {e}')
        result['traceback'] = redact_text(traceback.format_exc())
        if name == 'WEB' and pool.blocked:
            result['status'] = 'blocked'
    write_json(folder/'result.json', result)
    brief = {k: result[k] for k in ('name', 'ok', 'status')}
    brief['failed'] = [k for k, value in result['checks'].items() if not value]
    brief['tracks'] = [
        {'listener': role, **{k: f[k] for k in ('nick', 'frames', 'channels', 'bits', 'correlation', 'toneDb',
                                                'otherDb', 'quality', 'playoutDelta', 'ok') if k in f}}
        for role, take in result.get('takes', {}).items() for f in take['files']]
    brief['packets'] = result.get('packets', {})
    brief['stopMs'] = result.get('stopMs')
    if 'error' in result:
        brief['error'] = result['error']
    brief['result'] = str(folder/'result.json')
    print(json.dumps({k: v for k, v in brief.items() if k not in ('tracks', 'packets')}, ensure_ascii=False), flush=True)
    return brief


def main():
    lower_priority()
    priority_job()
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, required=True, help='new directory')
    p.add_argument('--probe', type=Path, default=PROBE)
    p.add_argument('--old-probe', type=Path, default=OLD)
    p.add_argument('--cases', choices=CASES, nargs='+', default=CASES)
    p.add_argument('--immediate', action='store_true', help='arm at connection, before the initial jitter measurement')
    p.add_argument('--channel', choices=['chrome', 'msedge'])
    p.add_argument('--server', help='R2 API base including /api/livemix/collab/; omitted = owned local server')
    p.add_argument('--lan', action='store_true', help='real LAN/public candidates instead of loopback (UPnP stays off)')
    p.add_argument('--device-rate', type=int, choices=[44100, 48000], default=48000)
    p.add_argument('--wire-rate', type=int, choices=[44100, 48000], default=48000)
    p.add_argument('--block', type=int, default=128)
    args = p.parse_args()
    args.output = args.output.resolve()
    args.probe, args.old_probe = args.probe.resolve(), args.old_probe.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    summary = {'cases': [], 'command': sys.argv, 'ok': False}
    for name, path in [('probe', args.probe), ('oldProbe', args.old_probe)]:
        if name == 'oldProbe' and 'OLD' not in args.cases:
            continue
        with path.open('rb') as f:
            summary[name] = {'path': str(path), 'sha256': hashlib.file_digest(f, 'sha256').hexdigest()}
    pool = BrowserPool(args.output, args.channel, fixture_seconds=60)
    try:
        service = contextlib.nullcontext(args.server) if args.server else local_server(args.output)
        with service as api:
            for case in args.cases:
                summary['cases'].append(run_case(args, pool, api, case))
                write_json(args.output/'summary.json', summary)
        summary['ok'] = all(c['ok'] for c in summary['cases'])
    finally:
        pool.close()
        write_json(args.output/'summary.json', summary)
    return 0 if summary['ok'] else 1


if __name__ == '__main__':
    sys.exit(main())
