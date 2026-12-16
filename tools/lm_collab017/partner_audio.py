"""Offline Studio take measurements shared by the loopback and roomc runs."""
from pathlib import Path
import math

import numpy as np
from audio import LEVEL, TONES
from recordings import read_wav

PLUGIN_HZ = 967
MAX_BLEED_DB = -60
MIN_CORRELATION = .98


def db(amplitude):
    return 20 * math.log10(max(1e-12, float(amplitude)))


def bands(x, rate):
    """Peak sine amplitude over the entire file, including its two edges."""
    n = rate
    if len(x) < n:
        raise ValueError('less than one second of PCM')
    # 50% overlap, including a full final window ending at the last sample.
    w = np.hanning(n)
    peak = np.zeros((n//2 + 1, x.shape[1]))
    for i in [*range(0, len(x)-n, n//2), len(x)-n]:
        spectrum = np.abs(np.fft.rfft(x[i:i+n]*w[:, None], axis=0))
        np.maximum(peak, spectrum, out=peak)
    peak *= 2 / w.sum()

    def level(hz):
        k = round(hz*n/rate)
        return peak[k-5:k+6].max(axis=0)
    return level


def identify(x, rate, voice):
    """Phase-independent correlation and amplitude for every 10 ms, L/R separately."""
    n = round(rate * .01)
    blocks = x[:len(x)//n*n].reshape(-1, n, x.shape[1])
    frequency = np.asarray(TONES[voice][:x.shape[1]])
    phase = np.exp(-2j*np.pi*np.arange(n)[:, None]*frequency/rate)
    z = np.abs(np.einsum('ijk,jk->ik', blocks, phase)) * (2/n)
    rms = np.sqrt(np.mean(blocks**2, axis=1))
    corr = z / np.maximum(np.sqrt(2)*rms, 1e-12)
    return {'correlation': float(np.median(corr, axis=0).min()),
            'firstLevel': float(z[0].min()), 'lastLevel': float(z[-1].min()),
            'level': float(np.median(z, axis=0).min()),
            'lowWindows': int((z.min(axis=1) < .7*LEVEL).sum())}


def silence(pcm):
    active = np.flatnonzero(np.any(pcm != 0, axis=1))
    gaps = np.diff(np.r_[-1, active, len(pcm)]) - 1
    return {'leadingZeros': int(gaps[0]), 'trailingZeros': int(gaps[-1]), 'longestZeros': int(gaps.max())}


def inspect_file(clip, voice, case, expected_rate=48000):
    channels = 1 if voice == 3 else 2
    meta, pcm = read_wav(Path(clip['path']), channels)
    rate = meta['rate']
    x = pcm.astype(np.float64) / 8388608
    levels = bands(x, rate)
    tone = db(levels(PLUGIN_HZ).max())
    other = db(max(levels(hz).max() for i, pair in enumerate(TONES) if i != voice for hz in pair))
    first, last = identify(x[:rate], rate, voice), identify(x[-rate:], rate, voice)
    leaving = case == 'LEAVE' and clip['partner']
    measurement = identify(x[:rate] if leaving else x, rate, voice)
    q = clip.get('quality', {})
    zeros = silence(pcm)
    gap = q.get('silentFrames', 0) + q.get('playoutSilentFrames', 0)
    checks = {
        'metadata': (rate == expected_rate and meta['frames'] == clip['frames'] and channels == clip['channels']
                     and (not clip['partner'] or q.get('frames') == len(pcm))),
        'start': zeros['leadingZeros'] <= 1 and first['firstLevel'] > .7*LEVEL,
        'source': (min(first['correlation'], measurement['correlation']) >= MIN_CORRELATION
                   and .7*LEVEL < measurement['level'] < 1.3*LEVEL),
        'toneRejected': tone < MAX_BLEED_DB, 'otherVoicesRejected': other < MAX_BLEED_DB,
    }
    if leaving:
        checks['silentTail'] = zeros['trailingZeros'] >= rate and not np.any(pcm[-rate:])
        checks['quality'] = (q['silentFrames'] == q['longestGapFrames'] >= rate and
                             abs(q['longestGapFrames'] - zeros['trailingZeros']) <= 1)
    else:
        checks['end'] = last['correlation'] >= MIN_CORRELATION and last['lastLevel'] > .7*LEVEL
        if case == 'RESTART' and clip['partner']:
            checks['shortRecovery'] = (0 < gap <= rate*2 and q['longestGapFrames'] > 0
                                       and abs(q['longestGapFrames'] - zeros['longestZeros']) <= 1)
        else:
            checks['continuous'] = gap == 0 and not q.get('concealedFrames', 0) and not measurement['lowWindows']
    return {**clip, **meta, **measurement, **zeros, 'toneDb': tone, 'otherDb': other,
            'first': first, 'last': last, 'checks': checks, 'ok': all(checks.values())}


def inspect_ring(capture, start, end, nick, leaving):
    # The OBS peer ring carries the processed ordinary stream even if the
    # monitoring volume changes. Use the same receiver clock as the take.
    slot = next(p['slot'] for p in start['session']['people'] if p['nick'] == nick)
    x = capture[start['frame']:end['frame'], 2+slot*2:4+slot*2]
    rate = start['rate']
    levels = [db(bands(y, rate)(PLUGIN_HZ).min()) for y in (x[:rate], x[-rate:])]
    return {'nick': nick, 'toneDb': levels[0] if leaving else min(levels), 'startEndDb': levels,
            'ok': len(x) >= rate and levels[0] > -12 and (levels[1] < -60 if leaving else levels[1] > -12)}


def inspect_take(case, clips, sources, seconds, capture, start, end, tones):
    expected_rate = start['rate']   # the recorder's engine rate (44.1 kHz devices record 44.1 kHz takes)
    files = [inspect_file(f, sources[f['nick']], case, expected_rate) for f in clips]
    rings = [inspect_ring(capture, start, end, nick, case == 'LEAVE') for nick in tones]
    lengths = {f['frames'] for f in files}
    checks = {'tracks': sorted(f['nick'] for f in files) == sorted(sources),
              'aligned': len(lengths) == 1 and len({f['position'] for f in files}) == 1,
              'duration': all(n >= seconds*expected_rate for n in lengths),
              'audio': all(f['ok'] for f in files), 'ordinaryTone': all(r['ok'] for r in rings)}
    return {'ok': all(checks.values()), 'files': files, 'rings': rings, 'checks': checks}
