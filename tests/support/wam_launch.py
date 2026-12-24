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

    Only window placement is inherited. Other seams are explicit per run."""
    env = {k: v for k, v in os.environ.items() if not k.startswith('WAM_')}
    env.update(identity_env(run_id, asset_sha256, candidate_id), HOME=str(home),
               WAM_TEST_BACKGROUND='1', WAM_TEST_MUTED='1',
               WAM_TEST_GEOMETRY=os.environ.get('WAM_TEST_GEOMETRY', '480x270+2400+1000'),
               WAM_TEST_ALL_WINDOW_GEOMETRY='1')
    # The suite's second scene-graph configuration (tests/CMakeLists.txt, label
    # `metal`) selects the route through this CTest-only name, so a stray
    # WAM_SCENEGRAPH_API in a developer's shell still cannot change a run.
    # An explicit WAM_SCENEGRAPH_API in `extra` wins.
    if os.environ.get('CTEST_WAM_SCENEGRAPH_API'):
        env['WAM_SCENEGRAPH_API'] = os.environ['CTEST_WAM_SCENEGRAPH_API']
    env.update({key: str(value) for key, value in extra.items()})
    parked = os.environ.get('WAM_TEST_GEOMETRY')
    if parked and '+' in parked and os.environ.get('WAM_TEST_ALL_WINDOW_GEOMETRY') == '1':
        # Pixel tests choose their window size. The caller owns its position.
        size = env['WAM_TEST_GEOMETRY'].partition('+')[0]
        env['WAM_TEST_GEOMETRY'] = size + parked[parked.index('+'):]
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
        try:
            code = child.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            stacks = log.with_name(log.name + '.sample.txt')
            with contextlib.suppress(OSError, subprocess.SubprocessError):
                subprocess.run(['/usr/bin/sample', str(child.pid), '1', '-file', str(stacks)],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=15)
            child.kill()
            try:
                child.wait(timeout=10)
                fate = 'killed'
            except subprocess.TimeoutExpired:
                fate = 'still alive 10 s after SIGKILL (stuck in the kernel)'
            raise AssertionError(f'WAM pid {child.pid} did not exit within {timeout:g} s and was {fate}; '
                                 f'stacks: {stacks}; log: {log}\n'
                                 + log.read_text(errors='replace')[-3000:])
    return code, log.read_text(errors='replace')
