#!/usr/bin/env python3
"""Orchestrate existing E-MU silent-stream tools; no tone or fault injection.

This file records the orchestration used for this hardware qualification.
Running it opens audio streams and changes rate/buffer temporarily through
hal-stream, which restores those settings when it exits or handles SIGTERM.
"""

import argparse
import datetime
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import time


REPOSITORY = Path(__file__).resolve().parents[3]
DEFAULT_OUTPUT = REPOSITORY / 'captures/qualification/2026-11-28-0204/matrix'
NO_GROWTH = (
    'usbErrors', 'shortPlayback', 'unmappedFrames', 'unmappedAhead',
    'bindRaces', 'framesDropped', 'recoveryFailures', 'recoveries',
    'resyncs', 'deadFrames', 'tsResets', 'unfilledPlayback',
    'outputUnderruns', 'inputUnderruns', 'inputOverruns', 'emptyCapture',
    'framesUnreconciled',
)
PROGRESS = ('framesBound', 'framesToOutput', 'framesCaptured', 'framesPlayed')
CASES = (
    ('44100-512', 44100, 512),
    ('48000-512', 48000, 512),
    ('88200-512', 88200, 512),
    ('96000-512', 96000, 512),
    ('176400-512', 176400, 512),
    ('48000-after-176400', 48000, 512),
    ('192000-512', 192000, 512),
    ('48000-after-192000', 48000, 512),
    ('48000-128', 48000, 128),
    ('96000-128', 96000, 128),
)


class QualificationFailure(Exception):
    pass


def parse_snapshot(contents):
    counters = {}
    for line in contents.splitlines():
        match = re.fullmatch(r'\s*([A-Za-z][A-Za-z0-9]*)\s+(-?\d+)\s*', line)
        if match:
            counters[match.group(1)] = int(match.group(2))
    rate = re.search(r'^\s*sample rate\s+(\d+) Hz\s*$', contents, re.MULTILINE)
    mode = re.search(r'^\s*input mode\s+(\w+) -> capture (on|off)\s*$', contents, re.MULTILINE)
    volume = re.search(r'^\s*output volume\s+(.+)$', contents, re.MULTILINE)
    mute = re.search(r'^\s*output mute\s+(on|off)\s*$', contents, re.MULTILINE)
    return {
        'counters': counters,
        'sample_rate': int(rate.group(1)) if rate else None,
        'input_mode': mode.group(1) if mode else None,
        'capture_visible': mode.group(2) if mode else None,
        'output_volume': volume.group(1).strip() if volume else None,
        'output_mute': mute.group(1) if mute else None,
    }


def require(condition, message):
    if not condition:
        raise QualificationFailure(message)


def terminate_and_wait(child):
    if child.poll() is None:
        child.terminate()
        try:
            child.wait(timeout=15)
        except subprocess.TimeoutExpired as error:
            raise QualificationFailure(
                f'child PID {child.pid} did not exit after SIGTERM; no SIGKILL sent'
            ) from error


def run_command(arguments, environment, logfile, timeout=10):
    with logfile.open('w') as output:
        child = subprocess.Popen(arguments, cwd=REPOSITORY, env=environment,
                                 stdout=output, stderr=subprocess.STDOUT)
        try:
            try:
                status = child.wait(timeout=timeout)
            except subprocess.TimeoutExpired as error:
                raise QualificationFailure(f'timed out: {arguments[0]} (see {logfile})') from error
        finally:
            terminate_and_wait(child)
    contents = logfile.read_text(errors='replace')
    require(status == 0, f'command returned {status}: {arguments[0]} (see {logfile})')
    return contents


def snapshot(environment, destination):
    contents = run_command([str(REPOSITORY / 'build/bin/hal-check')], environment, destination)
    return parse_snapshot(contents)


def check_idle(view, initial=None):
    counters = view['counters']
    require(counters.get('engineStreaming') == 0,
            f"transport not idle: engineStreaming={counters.get('engineStreaming')}")
    require(counters.get('ioClients') == 0,
            f"clients remain: ioClients={counters.get('ioClients')}")
    require(counters.get('engineAlive') == 1,
            f"device not alive: engineAlive={counters.get('engineAlive')}")
    require(view['input_mode'] == 'on' and view['capture_visible'] == 'on',
            f"input must remain on, got {view['input_mode']}/{view['capture_visible']}")
    if initial is not None:
        for key in ('sample_rate', 'input_mode', 'output_volume', 'output_mute'):
            require(view[key] == initial[key],
                    f'{key} not restored: {view[key]!r}, initially {initial[key]!r}')


def check_streaming(view, rate, label):
    require(view['sample_rate'] == rate,
            f"{label}: actual rate {view['sample_rate']} != {rate}")
    require(view['input_mode'] == 'on' and view['capture_visible'] == 'on',
            f'{label}: input is not on/visible')
    for key in ('engineStreaming', 'engineRunning', 'engineAlive', 'inputEnabled'):
        require(view['counters'].get(key) == 1,
                f"{label}: {key}={view['counters'].get(key)}, wanted 1")


def measured_deltas(before, after):
    delta = {}
    for key in PROGRESS + NO_GROWTH:
        require(key in before['counters'] and key in after['counters'],
                f'missing diagnostic counter {key}')
        delta[key] = after['counters'][key] - before['counters'][key]
    return delta


def save_summary(output, summary):
    temporary = output / 'summary.json.tmp'
    temporary.write_text(json.dumps(summary, indent=2) + '\n')
    temporary.replace(output / 'summary.json')


def run_case(case, environment, output, initial, result):
    name, rate, buffer = case
    stem = output / name
    stream_log = Path(str(stem) + '-stream.log')
    command = [str(REPOSITORY / 'build/bin/hal-stream'), '--rate', str(rate),
               '--buffer', str(buffer), '--seconds', '10']
    result.update({'name': name, 'rate': rate, 'buffer': buffer, 'command': command,
                   'status': 'running'})
    child = None
    try:
        with stream_log.open('w') as stream_output:
            child = subprocess.Popen(command, cwd=REPOSITORY, env=environment,
                                     stdout=stream_output, stderr=subprocess.STDOUT)
            try:
                deadline = time.monotonic() + 8
                while True:
                    text = stream_log.read_text(errors='replace')
                    match = re.search(r'^streaming (.+) (\d+) Hz (\d+) frames$', text, re.MULTILINE)
                    if match:
                        require(match.group(1) == environment['EMU_DEVICE'],
                                f'{name}: stream selected a different UID')
                        require(int(match.group(2)) == rate and int(match.group(3)) == buffer,
                                f'{name}: requested {rate}/{buffer}, read-back {match.group(2)}/{match.group(3)}')
                        result['readback'] = {'uid': match.group(1), 'rate': int(match.group(2)),
                                              'buffer': int(match.group(3))}
                        break
                    require(child.poll() is None, f'{name}: stream exited before read-back; see {stream_log}')
                    require(time.monotonic() < deadline, f'{name}: no streaming read-back within 8 s')
                    time.sleep(0.05)

                time.sleep(2)
                require(child.poll() is None, f'{name}: stream exited during settling')
                result['before'] = snapshot(environment, Path(str(stem) + '-before.log'))
                result['before_monotonic'] = time.monotonic()
                check_streaming(result['before'], rate, name + ' before')
                time.sleep(4)
                require(child.poll() is None, f'{name}: stream exited during measurement')
                result['after'] = snapshot(environment, Path(str(stem) + '-after.log'))
                result['after_monotonic'] = time.monotonic()
                check_streaming(result['after'], rate, name + ' after')
                result['deltas'] = measured_deltas(result['before'], result['after'])
                for key in PROGRESS:
                    require(result['deltas'][key] > 0,
                            f"{name}: {key} did not progress ({result['deltas'][key]})")
                require(result['deltas']['framesBound'] == result['deltas']['framesToOutput'],
                        f"{name}: bound/written deltas differ: {result['deltas']['framesBound']}/{result['deltas']['framesToOutput']}")
                for key in NO_GROWTH:
                    require(result['deltas'][key] == 0,
                            f"{name}: {key} changed by {result['deltas'][key]}")
                try:
                    result['stream_exit_code'] = child.wait(timeout=15)
                except subprocess.TimeoutExpired as error:
                    raise QualificationFailure(f'{name}: stream did not finish after 10 s') from error
                require(result['stream_exit_code'] == 0,
                        f"{name}: hal-stream returned {result['stream_exit_code']}; see {stream_log}")
            finally:
                terminate_and_wait(child)
    finally:
        # The stream has been waited for before inspecting restoration/idle.
        # This runs on failures too, without injecting faults or mutating mode.
        if child is None or child.poll() is not None:
            for attempt in range(1, 21):
                result['idle'] = snapshot(environment, Path(str(stem) + f'-idle-{attempt:02}.log'))
                counters = result['idle']['counters']
                if counters.get('engineStreaming') == 0 and counters.get('ioClients') == 0:
                    break
                time.sleep(0.1)
            check_idle(result['idle'], initial)
    result['status'] = 'passed'


def stop_request(signum, frame):
    del frame
    raise QualificationFailure(f'interrupted by signal {signum}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--device', default='3F19', help='unique UID/serial substring (default: 3F19)')
    parser.add_argument('--output', type=Path, default=DEFAULT_OUTPUT,
                        help='new or empty directory for snapshots and summary.json')
    args = parser.parse_args()
    output = args.output.resolve()
    require(not output.exists() or not any(output.iterdir()),
            f'output directory is not empty: {output}; choose another --output')
    output.mkdir(parents=True, exist_ok=True)
    environment = dict(os.environ, EMU_DEVICE=args.device)
    summary = {'started_utc': datetime.datetime.now(datetime.timezone.utc).isoformat(),
               'repository': str(REPOSITORY), 'selector': args.device, 'cases': [],
               'status': 'running', 'limits': 'Silent transport qualification; sample values and analog quality are not checked.'}
    try:
        selected = run_command([str(REPOSITORY / 'build/bin/hal-stream'), '--uid'], environment,
                               output / 'selected-uid.log').strip()
        require(selected.startswith('net.batarelo.EMUTrackerPre.') and '\n' not in selected,
                f'invalid or ambiguous resolved UID: {selected!r}')
        environment['EMU_DEVICE'] = selected
        summary['uid'] = selected
        summary['initial'] = snapshot(environment, output / 'initial.log')
        check_idle(summary['initial'])
        require(summary['initial']['sample_rate'] is not None, 'initial sample rate unavailable')
        for index, case in enumerate(CASES, 1):
            result = {}
            summary['cases'].append(result)
            print(f'[{index}/{len(CASES)}] {case[0]}: starting', flush=True)
            try:
                run_case(case, environment, output, summary['initial'], result)
            except Exception as error:
                result['status'] = 'failed'
                result['error'] = str(error)
                raise
            save_summary(output, summary)
            print(f"[{index}/{len(CASES)}] {case[0]}: PASS; bound +{result['deltas']['framesBound']}, capture +{result['deltas']['framesCaptured']}", flush=True)
        summary['final'] = snapshot(environment, output / 'final.log')
        check_idle(summary['final'], summary['initial'])
        summary['status'] = 'passed'
        print(f'PASS: {len(CASES)} silent cases; snapshots: {output}', flush=True)
        return 0
    except Exception as error:
        summary['status'] = 'failed'
        summary['error'] = str(error)
        print(f'FAIL: {error}', file=sys.stderr, flush=True)
        return 1
    finally:
        summary['finished_utc'] = datetime.datetime.now(datetime.timezone.utc).isoformat()
        save_summary(output, summary)


if __name__ == '__main__':
    for handled_signal in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        signal.signal(handled_signal, stop_request)
    try:
        sys.exit(main())
    except QualificationFailure as error:
        print(f'FAIL: {error}', file=sys.stderr, flush=True)
        sys.exit(1)
