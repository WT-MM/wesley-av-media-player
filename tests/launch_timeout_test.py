"""An exit notification can precede waitpid status on macOS."""
from pathlib import Path
import subprocess
import tempfile
from unittest.mock import patch

from support import wam_launch


with tempfile.TemporaryDirectory(dir=Path.cwd()) as scratch:
    log = Path(scratch, 'run.log')
    with patch.object(subprocess, 'Popen') as spawn, patch.object(subprocess, 'run') as sample:
        child = spawn.return_value
        child.wait.side_effect = [subprocess.TimeoutExpired('wam', 10), -11]
        child.poll.return_value = None
        code, _ = wam_launch.run('wam', [], {}, log, 10)
        assert code == -11
        child.kill.assert_not_called()
        sample.assert_not_called()

    with patch.object(subprocess, 'Popen') as spawn, patch.object(subprocess, 'run') as sample:
        child = spawn.return_value
        child.wait.side_effect = [subprocess.TimeoutExpired('wam', 0), -9]
        child.poll.return_value = None
        try:
            wam_launch.run('wam', [], {}, log, 0)
        except AssertionError as exc:
            assert 'still running at' in str(exc)
        else:
            raise AssertionError('a live child exceeded the deadline')
        child.kill.assert_called_once()
        sample.assert_called_once()
