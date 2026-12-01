"""Check the editor harness's launch environment without opening a window."""
import os
from unittest.mock import patch

from support.wam_launch import seam_env


with patch.dict(os.environ, {}, clear=True):
    quiet = seam_env('test-home')
    assert quiet.get('WAM_TEST_ALL_WINDOW_GEOMETRY') == '1', 'secondary windows must also be parked'
    assert quiet['WAM_TEST_BACKGROUND'] == quiet['WAM_TEST_MUTED'] == '1'

with patch.dict(os.environ, WAM_TEST_GEOMETRY='480x270+1908+1068'):
    assert seam_env('test-home')['WAM_TEST_GEOMETRY'] == '480x270+1908+1068'
    sized = seam_env('test-home', WAM_TEST_GEOMETRY='1280x720+1908+1068')
    assert sized['WAM_TEST_GEOMETRY'] == '1280x720+1908+1068'
