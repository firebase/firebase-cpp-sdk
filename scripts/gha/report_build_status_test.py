# Copyright 2026 Google LLC
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Unit tests for report_build_status.download_logs_zip."""

import io
import os
import sys
import unittest
from unittest import mock
import zipfile

import requests

# Stub optional report-formatting deps when running outside the GHA venv.
for _mod in (
    "dateutil",
    "dateutil.parser",
    "dateutil.relativedelta",
    "dateutil.utils",
    "progress",
    "progress.bar",
):
  try:
    __import__(_mod)
  except ImportError:
    sys.modules[_mod] = mock.MagicMock()

# Allow importing sibling modules in scripts/gha/.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import report_build_status


def _make_zip_bytes(filename="check_and_prepare.txt", content="ok"):
  buf = io.BytesIO()
  with zipfile.ZipFile(buf, "w") as zf:
    zf.writestr(filename, content)
  return buf.getvalue()


class _FakeResponse:
  def __init__(self, status_code=200, content=b"", content_exc=None):
    self.status_code = status_code
    self._content = content
    self._content_exc = content_exc

  @property
  def content(self):
    if self._content_exc is not None:
      raise self._content_exc
    return self._content

  def __enter__(self):
    return self

  def __exit__(self, exc_type, exc_val, exc_tb):
    return False


class DownloadLogsZipTest(unittest.TestCase):

  @mock.patch.object(report_build_status.time, "sleep")
  @mock.patch.object(report_build_status.requests, "get")
  def test_succeeds_on_first_attempt(self, mock_get, mock_sleep):
    payload = _make_zip_bytes("a.txt", "hello")
    mock_get.return_value = _FakeResponse(status_code=200, content=payload)

    zf = report_build_status.download_logs_zip(
        "https://api.github.com/logs/1", "tok-1")
    self.assertIsNotNone(zf)
    with zf:
      self.assertEqual(zf.read("a.txt").decode(), "hello")
    self.assertEqual(mock_get.call_count, 1)
    mock_sleep.assert_not_called()

  @mock.patch.object(report_build_status.time, "sleep")
  @mock.patch.object(report_build_status.requests, "get")
  def test_retries_after_chunked_encoding_error(self, mock_get, mock_sleep):
    payload = _make_zip_bytes("b.txt", "recovered")
    mock_get.side_effect = [
        _FakeResponse(
            status_code=200,
            content_exc=requests.exceptions.ChunkedEncodingError(
                "Response ended prematurely")),
        _FakeResponse(status_code=200, content=payload),
    ]

    zf = report_build_status.download_logs_zip(
        "https://api.github.com/logs/2", "tok-2", retries=3, backoff_seconds=1)
    self.assertIsNotNone(zf)
    with zf:
      self.assertEqual(zf.read("b.txt").decode(), "recovered")
    self.assertEqual(mock_get.call_count, 2)
    mock_sleep.assert_called_once_with(1)

  @mock.patch.object(report_build_status.time, "sleep")
  @mock.patch.object(report_build_status.requests, "get")
  def test_retries_after_bad_zip_file(self, mock_get, mock_sleep):
    payload = _make_zip_bytes("c.txt", "valid-zip")
    mock_get.side_effect = [
        _FakeResponse(status_code=200, content=b"not-a-zip"),
        _FakeResponse(status_code=200, content=payload),
    ]

    zf = report_build_status.download_logs_zip(
        "https://api.github.com/logs/3", "tok-3", retries=3, backoff_seconds=2)
    self.assertIsNotNone(zf)
    with zf:
      self.assertEqual(zf.read("c.txt").decode(), "valid-zip")
    self.assertEqual(mock_get.call_count, 2)
    mock_sleep.assert_called_once_with(2)

  @mock.patch.object(report_build_status.time, "sleep")
  @mock.patch.object(report_build_status.requests, "get")
  def test_retries_retryable_http_status_with_backoff(
      self, mock_get, mock_sleep):
    payload = _make_zip_bytes("d.txt", "after-502")
    mock_get.side_effect = [
        _FakeResponse(status_code=502),
        _FakeResponse(status_code=503),
        _FakeResponse(status_code=200, content=payload),
    ]

    zf = report_build_status.download_logs_zip(
        "https://api.github.com/logs/4", "tok-4", retries=4, backoff_seconds=2)
    self.assertIsNotNone(zf)
    with zf:
      self.assertEqual(zf.read("d.txt").decode(), "after-502")
    self.assertEqual(mock_get.call_count, 3)
    self.assertEqual(mock_sleep.call_args_list, [mock.call(2), mock.call(4)])

  @mock.patch.object(report_build_status.time, "sleep")
  @mock.patch.object(report_build_status.requests, "get")
  def test_does_not_retry_410_expired_logs(self, mock_get, mock_sleep):
    mock_get.return_value = _FakeResponse(status_code=410)

    zf = report_build_status.download_logs_zip(
        "https://api.github.com/logs/5", "tok-5", retries=4, backoff_seconds=2)
    self.assertIsNone(zf)
    self.assertEqual(mock_get.call_count, 1)
    mock_sleep.assert_not_called()

  @mock.patch.object(report_build_status.time, "sleep")
  @mock.patch.object(report_build_status.requests, "get")
  def test_returns_none_after_exhausting_retries(self, mock_get, mock_sleep):
    mock_get.side_effect = requests.exceptions.ChunkedEncodingError(
        "Response ended prematurely")

    zf = report_build_status.download_logs_zip(
        "https://api.github.com/logs/6", "tok-6", retries=3, backoff_seconds=1)
    self.assertIsNone(zf)
    self.assertEqual(mock_get.call_count, 3)
    self.assertEqual(mock_sleep.call_args_list, [mock.call(1), mock.call(2)])


if __name__ == "__main__":
  unittest.main()
