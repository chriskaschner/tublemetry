"""The Keychain scripts must carry every secret the ESPHome config uses.

Run against a fake `security` command and a copy of the scripts, so neither the
real Keychain nor esphome/secrets.yaml is touched.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest
import yaml

ROOT = Path(__file__).resolve().parent.parent
USED = set(re.findall(r"!secret\s+(\w+)", (ROOT / "esphome" / "tublemetry.yaml").read_text()))

FAKE_SECURITY = """#!/usr/bin/env bash
cmd="$1"; shift
while [[ $# -gt 0 ]]; do
  case "$1" in
    -a) account="$2"; shift 2 ;;
    -s) shift 2 ;;
    -w) if [[ $# -gt 1 ]]; then value="$2"; shift 2; else shift; fi ;;
    *) shift ;;
  esac
done
case "$cmd" in
  add-generic-password) printf '%s' "$value" > "$FAKE_KEYCHAIN/$account" ;;
  delete-generic-password) rm "$FAKE_KEYCHAIN/$account" 2>/dev/null ;;
  find-generic-password) cat "$FAKE_KEYCHAIN/$account" 2>/dev/null && echo ;;
esac
"""


@pytest.fixture
def repo(tmp_path):
    (tmp_path / "esphome").mkdir()
    (tmp_path / "keychain").mkdir()
    (tmp_path / "bin").mkdir()
    shutil.copytree(ROOT / "scripts", tmp_path / "scripts", ignore=shutil.ignore_patterns("*.py", "__pycache__"))
    fake = tmp_path / "bin" / "security"
    fake.write_text(FAKE_SECURITY)
    fake.chmod(0o755)
    return tmp_path


def run(repo: Path, script: str) -> subprocess.CompletedProcess:
    env = os.environ | {"PATH": f"{repo / 'bin'}:{os.environ['PATH']}", "FAKE_KEYCHAIN": str(repo / "keychain")}
    return subprocess.run(["bash", str(repo / "scripts" / script)], env=env, capture_output=True, text=True)


def write_secrets(repo: Path, values: dict) -> Path:
    path = repo / "esphome" / "secrets.yaml"
    path.write_text("".join(f'{k}: "{v}"\n' for k, v in values.items()))
    return path


def test_example_lists_every_secret_the_config_uses():
    example = yaml.safe_load((ROOT / "esphome" / "secrets.yaml.example").read_text())
    assert USED <= set(example)


def test_store_then_generate_restores_every_secret(repo):
    values = {k: f"value of {k}" for k in USED}
    values["wifi_ssid"] = "net "  # the old name really does end in a space
    path = write_secrets(repo, values)
    assert run(repo, "secrets-store.sh").returncode == 0
    path.unlink()
    res = run(repo, "secrets-generate.sh")
    assert res.returncode == 0, res.stdout
    assert yaml.safe_load(path.read_text()) == values


@pytest.mark.parametrize("missing", sorted(USED))
def test_store_keeps_the_saved_value_when_the_file_lacks_it(repo, missing):
    """An older secrets.yaml must not blank out a good Keychain entry."""
    (repo / "keychain" / missing).write_text("good")
    write_secrets(repo, {k: "x" for k in USED - {missing}})
    res = run(repo, "secrets-store.sh")
    assert res.returncode != 0
    assert missing in res.stdout + res.stderr
    assert (repo / "keychain" / missing).read_text() == "good"
