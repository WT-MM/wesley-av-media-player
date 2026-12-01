"""Launches WAM with its test seams armed and reads back what it reported.

The seams (WAM_TEST_*, src/qt/test_seams.hpp) exist only in a telemetry build
and only when WAM_NATIVE_BENCHMARK_TELEMETRY carries a valid run identity;
without it every seam is silently off. identity_env() is the one place that
identity is spelled.
"""
import contextlib
import hashlib
import json
import os
import subprocess
import time
import uuid
from pathlib import Path


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def identity_env(run_id=None, asset_sha256='0' * 64, candidate_id='1' * 64):
    """The telemetry run identity, on its own (a fresh run id unless given).

    For launchers that pass variables one by one, such as `open --env`."""
    return dict(WAM_NATIVE_BENCHMARK_TELEMETRY='1',
                WAM_NATIVE_BENCHMARK_RUN_ID=run_id or str(uuid.uuid4()),
                WAM_NATIVE_BENCHMARK_ASSET_SHA256=asset_sha256,
                WAM_NATIVE_BENCHMARK_CANDIDATE_ID=candidate_id)


def seam_env(home, run_id=None, asset_sha256='0' * 64, candidate_id='1' * 64, **extra):
    """The environment for a quiet, parked, muted seam launch with HOME=home.

    WAM_* variables inherited from the caller are dropped: a stray seam in the
    shell would silently change the run. Window placement can be supplied
    by the caller. In all-window mode a test may still choose its window size."""
    env = {k: v for k, v in os.environ.items() if not k.startswith('WAM_')}
    env.update(identity_env(run_id, asset_sha256, candidate_id), HOME=str(home),
               XDG_CONFIG_HOME=str(Path(home) / '.config'), WAM_TEST_BACKGROUND='1', WAM_TEST_MUTED='1',
               WAM_TEST_GEOMETRY=os.environ.get('WAM_TEST_GEOMETRY', '480x270+2400+1000'),
               WAM_TEST_ALL_WINDOW_GEOMETRY=os.environ.get('WAM_TEST_ALL_WINDOW_GEOMETRY', '1'))
    if env['WAM_TEST_ALL_WINDOW_GEOMETRY'] == '1' and 'WAM_TEST_GEOMETRY' in extra:
        size = str(extra['WAM_TEST_GEOMETRY']).split('+', 1)[0]
        _, separator, position = env['WAM_TEST_GEOMETRY'].partition('+')
        if separator:
            extra['WAM_TEST_GEOMETRY'] = size + '+' + position
    env.update({key: str(value) for key, value in extra.items()})
    return env


def records(text):
    """Every JSON object line in text (test reports, notices, telemetry)."""
    result = []
    for line in text.splitlines():
        # Other diagnostics share stderr; a brace-led line that is not JSON is
        # one of them, not a report.
        if line.startswith('{'):
            with contextlib.suppress(ValueError):
                result.append(json.loads(line))
    return result


def run(executable, args, env, log, timeout):
    """Runs WAM to completion with stdout/stderr in log. Returns (code, text).

    On timeout, samples the hung child's stacks into <log>.sample.txt, kills
    only that child and raises with the log tail, so a hang fails in bounded
    time with the evidence needed to find it."""
    log = Path(log)
    with log.open('w') as sink:
        child = subprocess.Popen([str(executable)] + [str(a) for a in args], env=env,
                                 stdin=subprocess.DEVNULL, stdout=sink, stderr=sink)
        deadline = time.monotonic() + timeout
        while True:
            try:
                code = child.wait(timeout=max(0, deadline - time.monotonic()))
                break
            except subprocess.TimeoutExpired:
                # Darwin can notify exit before waitpid can reap the status.
                # Some Python versions report an early timeout in that race.
                code = child.poll()
                if code is not None:
                    break
                if time.monotonic() < deadline:
                    continue
                stacks = log.with_name(log.name + '.sample.txt')
                stacks.unlink(missing_ok=True)
                with contextlib.suppress(OSError, subprocess.SubprocessError):
                    subprocess.run(['/usr/bin/sample', str(child.pid), '1', '-file', str(stacks)],
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=15)
                child.kill()
                try:
                    child.wait(timeout=10)
                    fate = 'terminated'
                except subprocess.TimeoutExpired:
                    fate = 'still alive 10 s after SIGKILL'
                raise AssertionError(f'WAM pid {child.pid} still running at {timeout:g} s; {fate}; '
                                     f'stacks: {stacks if stacks.is_file() else "unavailable"}; log: {log}\n'
                                     + log.read_text(errors='replace')[-3000:])
    return code, log.read_text(errors='replace')
