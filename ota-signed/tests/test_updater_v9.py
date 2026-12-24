#!/usr/bin/env python3
"""Isolated host regression tests for ota-signed/updater-v9.sh.

Every case runs in a fresh temporary directory.  systemctl is a Python fake
kept in that directory and first on PATH; no real service manager, car,
network, or production installation directory is contacted.  The activate
tests source only the function definitions from the real script and call
activate() in a child sh.  Timer tests run the real install-timer CLI.
"""

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest


ROOT = Path(__file__).resolve().parents[1]
UPDATER = ROOT / "updater-v9.sh"
REAL_MV = shutil.which("mv") or "/usr/bin/mv"

ITEMS = (
    "hellocar",
    "hicar-consumer",
    "sysroot",
    "bluez",
    "lib",
    "scripts/hellocar-session.sh",
    "scripts/hellocar-autostart.sh",
    "scripts/hellocar-audiokeep.sh",
    "systemd/hellocar-daily.service",
    "hellocar.env.sample",
    "hellocar.env",
)

RECOVERY = "er6-update-recover.service"
DAILY = "hellocar-daily.service"
TIMER_SERVICE = "er6-autoupdate.service"
TIMER = "er6-autoupdate.timer"
DROP = "10-recovery.conf"
UNITS = (
    RECOVERY,
    DAILY + ".d/" + DROP,
    TIMER_SERVICE + ".d/" + DROP,
    TIMER_SERVICE,
    TIMER,
)
OLD_PRESENT = (UNITS[0], UNITS[1], UNITS[3])

FAKE_SYSTEMCTL = r'''#!/usr/bin/env python3
import json
import os
from pathlib import Path
import shutil
import sys

DAILY = "hellocar-daily.service"
args = sys.argv[1:]
quiet = "--quiet" in args
words = [a for a in args if not a.startswith("-")]
if not words:
    sys.exit(1)
verb = words[0]
unit = words[1] if len(words) > 1 else None
state = Path(os.environ["FAKE_SYSTEMCTL_STATE"])
key = (verb + ":" + unit) if unit else verb
counts_path = state / "counts.json"
counts = json.loads(counts_path.read_text()) if counts_path.exists() else {}
index = counts.get(key, 0) + 1
counts[key] = index
counts_path.write_text(json.dumps(counts))
rules = json.loads(os.environ.get("FAKE_SYSTEMCTL_RULES", "{}"))
rule = rules.get(key) or rules.get(verb) or {}
failed = bool(rule.get("always")) or index in rule.get("fail_at", [])
apply_on_failure = bool(rule.get("apply_effect", False))
record = {"args": args, "key": key, "index": index}


def truthy(name):
    return os.environ.get(name, "0") == "1"


def snapshot():
    root = Path(os.environ["FAKE_SYSTEMD_DIR"])
    result = {}
    if root.exists():
        for path in sorted(root.rglob("*")):
            if path.is_file():
                result[path.relative_to(root).as_posix()] = path.read_text()
    return result


def do_effect():
    if verb == "stop":
        active_file = state / "active" / unit
        was_active = active_file.exists()
        if unit == DAILY and was_active:
            marker = Path(os.environ["FAKE_BASE"]) / ".update-stop-recovery"
            record["marker_at_stop"] = marker.read_text() if marker.is_file() else None
            if truthy("FAKE_STOP_CLEARS_BT"):
                bt = state / "active" / "bt.service"
                if bt.exists():
                    bt.unlink()
            if not truthy("FAKE_STOP_KEEP_RUN"):
                run = Path(os.environ["FAKE_RUN_DIR"])
                if run.exists():
                    shutil.rmtree(str(run))
        if active_file.exists():
            active_file.unlink()
    elif verb == "start":
        active_file = state / "active" / unit
        active_file.parent.mkdir(parents=True, exist_ok=True)
        active_file.write_text("active\n")
        if unit == DAILY and not truthy("FAKE_START_DAILY_UNHEALTHY"):
            run = Path(os.environ["FAKE_RUN_DIR"])
            run.mkdir(parents=True, exist_ok=True)
            for name in ("hellocar", "consumer", "watch", "bluez"):
                (run / (name + ".pid")).write_text(os.environ["FAKE_LIVE_PID"] + "\n")
            log = Path(os.environ["FAKE_HELLOCAR_LOG"])
            log.parent.mkdir(parents=True, exist_ok=True)
            with log.open("a") as stream:
                stream.write('{"event":"ready"}\n')
    elif verb == "enable":
        target = state / "enabled" / unit
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text("enabled\n")
    elif verb == "disable":
        target = state / "enabled" / unit
        if target.exists():
            target.unlink()
    elif verb == "daemon-reload":
        (state / "loaded.json").write_text(json.dumps(snapshot(), sort_keys=True))


mutations = {"stop", "start", "enable", "disable", "daemon-reload"}
result = 0
if failed:
    if apply_on_failure and verb in mutations:
        try:
            do_effect()
        except Exception as exc:
            record["effect_error"] = repr(exc)
    result = 1
elif verb in mutations:
    try:
        do_effect()
    except Exception as exc:
        record["effect_error"] = repr(exc)
        result = 1
elif verb == "is-active":
    active = (state / "active" / unit).exists()
    if not quiet:
        print("active" if active else "inactive")
    result = 0 if active else 3
elif verb == "is-enabled":
    enabled = (state / "enabled" / unit).exists()
    if not quiet:
        print("enabled" if enabled else "disabled")
    result = 0 if enabled else 1
else:
    result = 1
record["result"] = result
with (state / "calls.jsonl").open("a") as stream:
    stream.write(json.dumps(record, sort_keys=True) + "\n")
sys.exit(result)
'''

FAKE_SLEEP = r'''#!/bin/sh
if [ "$FAKE_ACK_UPDATE" = "1" ] && [ -f "$FAKE_RUN_DIR/update.request" ] && [ -f "$FAKE_RUN_DIR/hellocar.pid" ]; then
  _owner=$(sed -n '1p' "$FAKE_RUN_DIR/hellocar.pid")
  _id=$(cat "$FAKE_RUN_DIR/update.request")
  printf '%s:%s' "$_owner" "$_id" > "$FAKE_RUN_DIR/update.ack"
fi
exit 0
'''

FAKE_MV = r'''#!/bin/sh
last=
for arg in "$@"; do last=$arg; done
if [ "$FAKE_MV_FAIL_ON_SUFFIX" != "" ]; then
  case "$last" in
    *"$FAKE_MV_FAIL_ON_SUFFIX")
      if [ "$FAKE_MV_FAIL_ONCE" != "1" ] || [ ! -e "$FAKE_MV_FAILED_FLAG" ]; then
        : > "$FAKE_MV_FAILED_FLAG"
        exit 1
      fi
      ;;
  esac
fi
exec __REAL_MV__ "$@"
'''.replace("__REAL_MV__", REAL_MV)

FAKE_INSTALL = r'''#!/bin/sh
set -eu
for _item in hellocar hicar-consumer sysroot bluez lib scripts/hellocar-session.sh scripts/hellocar-autostart.sh scripts/hellocar-audiokeep.sh systemd/hellocar-daily.service hellocar.env.sample hellocar.env; do
  _dir=$(dirname "$HELLOCAR_BASE/$_item")
  mkdir -p "$_dir"
  printf '# new fixture: %s\n' "$_item" > "$HELLOCAR_BASE/$_item"
done
'''

ACTIVATE_WRAPPER = r'''#!/bin/sh
. "$TEST_UPDATER_LIB"
MODE=run
_cur=1
VER=2
_pkg="$TEST_PKG"
activate
exit $?
'''


def old_item(item):
    return "# old fixture: " + item + "\n"


def new_item(item):
    return "# new fixture: " + item + "\n"


def snapshot_dir(root):
    root = Path(root)
    result = {}
    if root.exists():
        for path in sorted(root.rglob("*")):
            if path.is_file():
                result[path.relative_to(root).as_posix()] = path.read_text()
    return result


class UpdaterV9Regression(unittest.TestCase):
    maxDiff = None

    def setUp(self):
        self._temp = tempfile.TemporaryDirectory(prefix="er6-updater-v9-test-")
        self.addCleanup(self._temp.cleanup)
        self.tmp = Path(self._temp.name)
        self.fakebin = self.tmp / "fakebin"
        self.fakebin.mkdir()
        self.fake_state = self.tmp / "fake-systemctl"
        (self.fake_state / "active").mkdir(parents=True)
        (self.fake_state / "enabled").mkdir(parents=True)
        self.write_executable(self.fakebin / "systemctl", FAKE_SYSTEMCTL)
        self.write_executable(self.fakebin / "sleep", FAKE_SLEEP)
        self.write_executable(self.fakebin / "mv", FAKE_MV)

    @staticmethod
    def write_executable(path, text):
        Path(path).write_text(text)
        Path(path).chmod(0o755)

    def fake_env(self, base, run, work, systemd):
        env = os.environ.copy()
        env.update({
            "PATH": str(self.fakebin) + ":" + os.environ.get("PATH", "/usr/bin:/bin"),
            "HELLOCAR_BASE": str(base),
            "HELLOCAR_RUN": str(run),
            "HELLOCAR_UPDATE_DIR": str(work),
            "HELLOCAR_UPDATE_SYSTEMD_DIR": str(systemd),
            "HELLOCAR_SCREEN": "0",
            "FAKE_SYSTEMCTL_STATE": str(self.fake_state),
            "FAKE_SYSTEMCTL_RULES": "{}",
            "FAKE_BASE": str(base),
            "FAKE_RUN_DIR": str(run),
            "FAKE_SYSTEMD_DIR": str(systemd),
            "FAKE_LIVE_PID": str(os.getpid()),
            "FAKE_HELLOCAR_LOG": str(base / "logs" / "hellocar.log"),
            "FAKE_ACK_UPDATE": "0",
            "FAKE_STOP_CLEARS_BT": "0",
            "FAKE_STOP_KEEP_RUN": "0",
            "FAKE_START_DAILY_UNHEALTHY": "0",
            "FAKE_MV_FAIL_ON_SUFFIX": "",
            "FAKE_MV_FAIL_ONCE": "0",
            "FAKE_MV_FAILED_FLAG": str(self.fake_state / "mv-failed"),
        })
        return env

    def set_fake_services(self, active=(), enabled=()):
        for name in active:
            target = self.fake_state / "active" / name
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text("active\n")
        for name in enabled:
            target = self.fake_state / "enabled" / name
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text("enabled\n")

    def fake_active(self, name):
        return (self.fake_state / "active" / name).exists()

    def fake_enabled(self, name):
        return (self.fake_state / "enabled" / name).exists()

    def calls(self):
        path = self.fake_state / "calls.jsonl"
        if not path.exists():
            return []
        return [json.loads(line) for line in path.read_text().splitlines() if line]

    def read_log(self, base):
        return (base / "logs" / "autoupdate.log").read_text()

    def make_activate_fixture(self):
        base = self.tmp / "base"
        run = self.tmp / "run"
        work = self.tmp / "work"
        systemd = self.tmp / "host-systemd"
        pkg = self.tmp / "fake-package"
        for item in ITEMS:
            path = base / item
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(old_item(item))
        (base / "state").mkdir(parents=True)
        (base / "state" / "identity.json").write_text('{"fixture":true}\n')
        (base / "VERSION").write_text("1\n")
        (base / "logs").mkdir(parents=True, exist_ok=True)
        (base / "logs" / "hellocar.log").write_text('{"event":"ready"}\n')
        run.mkdir()
        for name in ("hellocar", "consumer", "watch", "bluez"):
            (run / (name + ".pid")).write_text(str(os.getpid()) + "\n")
        pkg.mkdir()
        (pkg / "install.sh").write_text(FAKE_INSTALL)
        systemd.mkdir()
        self.set_fake_services(active=(DAILY, "bt.service"))

        source = UPDATER.read_text(encoding="utf-8")
        marker = "\nMODE=" + "$" + "{1:-}\n"
        self.assertIn(marker, source, "updater main-dispatch boundary not found")
        lib = self.tmp / "updater-functions.sh"
        lib.write_text(source.split(marker, 1)[0] + "\n")
        wrapper = self.tmp / "run-activate.sh"
        wrapper.write_text(ACTIVATE_WRAPPER)
        env = self.fake_env(base, run, work, systemd)
        env["TEST_UPDATER_LIB"] = str(lib)
        env["TEST_PKG"] = str(pkg)
        env["FAKE_ACK_UPDATE"] = "1"
        return {
            "base": base, "run": run, "work": work, "systemd": systemd,
            "pkg": pkg, "wrapper": wrapper, "env": env,
        }

    def run_activate(self, fx):
        result = subprocess.run(
            ["sh", str(fx["wrapper"])],
            env=fx["env"], cwd=str(self.tmp), text=True,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=45,
        )
        fx["result"] = result
        return result

    def assert_live_items(self, base, expected):
        for item in ITEMS:
            self.assertEqual((base / item).read_text(), expected(item), item)

    def test_activate_success_records_intent_before_stop_and_commits(self):
        fx = self.make_activate_fixture()
        result = self.run_activate(fx)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        base = fx["base"]
        self.assert_live_items(base, new_item)
        self.assertEqual((base / "VERSION").read_text(), "2\n")
        self.assertFalse((base / ".update-pending").exists())
        self.assertFalse((base / ".update-stop-recovery").exists())
        self.assertFalse((base / ".update-hold").exists())
        self.assertTrue(self.fake_active(DAILY))
        self.assertTrue(self.fake_active("bt.service"))
        self.assertTrue((fx["run"] / "hellocar.pid").is_file())
        backups = list((base / "backups").glob("update-from-1-*"))
        self.assertEqual(len(backups), 1)
        for item in ITEMS:
            self.assertEqual((backups[0] / "old" / item).read_text(), old_item(item))
        stops = [c for c in self.calls() if c["key"] == "stop:" + DAILY]
        self.assertEqual(len(stops), 1)
        self.assertEqual(stops[0]["result"], 0)
        self.assertEqual(
            stops[0].get("marker_at_stop"),
            "state=maybe-stopped\nwas_active=1\nmode=run\n",
        )
        starts = [c for c in self.calls() if c["key"] == "start:" + DAILY]
        self.assertEqual(len(starts), 1)
        self.assertEqual(starts[0]["result"], 0)
        self.assertIn("installed version 2; startup verified", self.read_log(base))

    def test_activate_stop_ok_but_bt_inactive_retains_evidence_without_restart(self):
        fx = self.make_activate_fixture()
        fx["env"]["FAKE_STOP_CLEARS_BT"] = "1"
        result = self.run_activate(fx)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        base = fx["base"]
        self.assertFalse(self.fake_active(DAILY))
        self.assertFalse(self.fake_active("bt.service"))
        self.assertFalse(fx["run"].exists())
        self.assert_live_items(base, old_item)
        self.assertEqual(
            (base / ".update-stop-recovery").read_text(),
            "state=maybe-stopped\nwas_active=1\nmode=run\n",
        )
        self.assertTrue((base / ".update-hold").is_file())
        self.assertTrue((base / ".update-pending" / "new" / "hellocar").is_file())
        self.assertFalse((base / ".update-pending" / "journal").exists())
        self.assertEqual(
            [c for c in self.calls() if c["key"].startswith("start:")], []
        )
        log = self.read_log(base)
        self.assertIn("cannot auto-restore daily: factory bt.service is not active", log)
        self.assertIn("stop recovery intent retained, updates paused", log)

    def test_activate_stop_ok_but_run_residue_retains_evidence_without_restart(self):
        fx = self.make_activate_fixture()
        fx["env"]["FAKE_STOP_KEEP_RUN"] = "1"
        result = self.run_activate(fx)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        base = fx["base"]
        self.assertFalse(self.fake_active(DAILY))
        self.assertTrue(self.fake_active("bt.service"))
        self.assertTrue((fx["run"] / "hellocar.pid").is_file())
        self.assert_live_items(base, old_item)
        self.assertEqual(
            (base / ".update-stop-recovery").read_text(),
            "state=maybe-stopped\nwas_active=1\nmode=run\n",
        )
        self.assertTrue((base / ".update-hold").is_file())
        self.assertTrue((base / ".update-pending" / "new" / "hellocar").is_file())
        self.assertEqual(
            [c for c in self.calls() if c["key"].startswith("start:")], []
        )
        self.assertIn(
            "cannot auto-restore daily: run directory still present",
            self.read_log(base),
        )

    def test_activate_safe_stop_failure_restarts_original_and_clears_intent(self):
        fx = self.make_activate_fixture()
        fx["env"]["FAKE_SYSTEMCTL_RULES"] = json.dumps({
            "stop:" + DAILY: {"fail_at": [1], "apply_effect": True},
        })
        result = self.run_activate(fx)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        base = fx["base"]
        self.assert_live_items(base, old_item)
        self.assertTrue(self.fake_active(DAILY))
        self.assertTrue(self.fake_active("bt.service"))
        self.assertTrue((fx["run"] / "hellocar.pid").is_file())
        self.assertFalse((base / ".update-stop-recovery").exists())
        self.assertFalse((base / ".update-hold").exists())
        self.assertFalse((base / ".update-pending").exists())
        stop = [c for c in self.calls() if c["key"] == "stop:" + DAILY][0]
        self.assertEqual(stop["result"], 1)
        self.assertIn("state=maybe-stopped", stop.get("marker_at_stop", ""))
        starts = [c for c in self.calls() if c["key"] == "start:" + DAILY]
        self.assertEqual(len(starts), 1)
        self.assertEqual(starts[0]["result"], 0)
        self.assertIn("old daily restarted and verified healthy; stop recovery intent cleared", self.read_log(base))

    def test_activate_restart_unhealthy_retains_intent_transaction_and_hold(self):
        fx = self.make_activate_fixture()
        fx["env"]["FAKE_SYSTEMCTL_RULES"] = json.dumps({
            "stop:" + DAILY: {"fail_at": [1], "apply_effect": True},
        })
        fx["env"]["FAKE_START_DAILY_UNHEALTHY"] = "1"
        result = self.run_activate(fx)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        base = fx["base"]
        self.assert_live_items(base, old_item)
        self.assertTrue(self.fake_active(DAILY))
        self.assertFalse(fx["run"].exists())
        self.assertEqual(
            (base / ".update-stop-recovery").read_text(),
            "state=maybe-stopped\nwas_active=1\nmode=run\n",
        )
        self.assertTrue((base / ".update-hold").is_file())
        self.assertTrue((base / ".update-pending" / "new" / "hellocar").is_file())
        self.assertFalse((base / ".update-pending" / "journal").exists())
        starts = [c for c in self.calls() if c["key"] == "start:" + DAILY]
        self.assertEqual(len(starts), 1)
        self.assertEqual(starts[0]["result"], 0)
        log = self.read_log(base)
        self.assertIn("old daily restart or health check failed", log)
        self.assertIn("stop recovery intent retained, updates paused", log)

    def test_activate_failed_stop_that_left_daily_healthy_does_not_restart(self):
        fx = self.make_activate_fixture()
        fx["env"]["FAKE_SYSTEMCTL_RULES"] = json.dumps({
            "stop:" + DAILY: {"fail_at": [1]},
        })
        result = self.run_activate(fx)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        base = fx["base"]
        self.assert_live_items(base, old_item)
        self.assertTrue(self.fake_active(DAILY))
        self.assertTrue((fx["run"] / "hellocar.pid").is_file())
        self.assertFalse((base / ".update-stop-recovery").exists())
        self.assertFalse((base / ".update-hold").exists())
        self.assertFalse((base / ".update-pending").exists())
        self.assertEqual(
            [c for c in self.calls() if c["key"] == "start:" + DAILY], []
        )
        self.assertIn("daily remained active and healthy; update aborted; stop recovery intent cleared", self.read_log(base))

    def test_boot_recovery_rechecks_safety_and_resume_clears_only_after_health(self):
        fx = self.make_activate_fixture()
        fx["env"]["FAKE_STOP_CLEARS_BT"] = "1"
        result = self.run_activate(fx)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        base = fx["base"]
        env = fx["env"]

        # The manual entry must not drop evidence while TX remains and daily is down.
        resume = subprocess.run(
            ["sh", str(UPDATER), "resume"], env=env, cwd=str(self.tmp), text=True,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=20,
        )
        self.assertEqual(resume.returncode, 1, resume.stdout + resume.stderr)
        self.assertTrue((base / ".update-stop-recovery").is_file())
        self.assertTrue((base / ".update-hold").is_file())
        self.assertTrue((base / ".update-pending").is_dir())

        # Simulate later boot recovery after the factory Bluetooth service is back.
        (self.fake_state / "active" / "bt.service").write_text("active\n")
        boot = subprocess.run(
            ["sh", str(UPDATER), "recover-boot"], env=env, cwd=str(self.tmp), text=True,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=20,
        )
        self.assertEqual(boot.returncode, 0, boot.stdout + boot.stderr)
        self.assertFalse((base / ".update-pending").exists())
        self.assertTrue(self.fake_active(DAILY))
        self.assertTrue((fx["run"] / "hellocar.pid").is_file())
        self.assertTrue((base / ".update-stop-recovery").is_file())
        self.assertTrue((base / ".update-hold").is_file())
        queued = [c for c in self.calls() if c["key"] == "start:" + DAILY]
        self.assertEqual(len(queued), 1)
        self.assertIn("--no-block", queued[0]["args"])
        self.assertIn("queued daily start; updates paused until healthy and reviewed", self.read_log(base))

        resumed = subprocess.run(
            ["sh", str(UPDATER), "resume"], env=env, cwd=str(self.tmp), text=True,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=20,
        )
        self.assertEqual(resumed.returncode, 0, resumed.stdout + resumed.stderr)
        self.assertFalse((base / ".update-stop-recovery").exists())
        self.assertFalse((base / ".update-hold").exists())
        self.assertTrue(self.fake_active(DAILY))

    def make_timer_fixture(self, active=(), enabled=()):
        base = self.tmp / "timer-base"
        run = self.tmp / "timer-run"
        work = self.tmp / "timer-work"
        systemd = self.tmp / "host-systemd"
        for unit in UNITS:
            source = base / "systemd" / unit
            source.parent.mkdir(parents=True, exist_ok=True)
            source.write_text("# new unit: " + unit + "\n")
        for unit in OLD_PRESENT:
            live = systemd / unit
            live.parent.mkdir(parents=True, exist_ok=True)
            live.write_text("# old unit: " + unit + "\n")
        (self.fake_state / "loaded.json").write_text(
            json.dumps(snapshot_dir(systemd), sort_keys=True)
        )
        self.set_fake_services(active=active, enabled=enabled)
        return {
            "base": base, "run": run, "work": work, "systemd": systemd,
            "env": self.fake_env(base, run, work, systemd),
        }

    def run_timer(self, fx):
        result = subprocess.run(
            ["sh", str(UPDATER), "install-timer"],
            env=fx["env"], cwd=str(self.tmp), text=True,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30,
        )
        fx["result"] = result
        return result

    def old_snapshot(self):
        return {unit: "# old unit: " + unit + "\n" for unit in OLD_PRESENT}

    def new_snapshot(self):
        return {unit: "# new unit: " + unit + "\n" for unit in UNITS}

    def loaded_snapshot(self):
        return json.loads((self.fake_state / "loaded.json").read_text())

    def assert_timer_backup(self, base):
        backups = list((base / "backups").glob("systemd-*"))
        self.assertEqual(len(backups), 1)
        backup = backups[0]
        self.assertTrue(backup.is_dir())
        for unit in UNITS:
            self.assertEqual((backup / "new" / unit).read_text(), "# new unit: " + unit + "\n")
        for unit in OLD_PRESENT:
            self.assertEqual((backup / "old" / unit).read_text(), "# old unit: " + unit + "\n")
        for unit in set(UNITS) - set(OLD_PRESENT):
            self.assertFalse((backup / "old" / unit).exists())
        self.assertEqual((backup / "present").read_text().splitlines(), list(OLD_PRESENT))
        self.assertEqual((backup / "absent").read_text().splitlines(), [UNITS[2], UNITS[4]])
        return backup

    def test_timer_success_installs_all_units_and_activates_services(self):
        fx = self.make_timer_fixture()
        result = self.run_timer(fx)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        base = fx["base"]
        self.assertEqual(snapshot_dir(fx["systemd"]), self.new_snapshot())
        self.assertEqual(self.loaded_snapshot(), self.new_snapshot())
        self.assertTrue(self.fake_active(RECOVERY))
        self.assertTrue(self.fake_active(TIMER))
        self.assertTrue(self.fake_enabled(TIMER))
        self.assertFalse((base / ".update-hold").exists())
        self.assertFalse((base / ".update-stop-recovery").exists())
        backup = self.assert_timer_backup(base)
        self.assertIn("recovery ready and timer active; previous unit backup " + str(backup), self.read_log(base))
        mutations = [c["key"] for c in self.calls() if c["result"] == 0 and c["key"].split(":")[0] in {"daemon-reload", "start", "enable"}]
        self.assertEqual(mutations, [
            "daemon-reload", "start:" + RECOVERY, "enable:" + TIMER, "start:" + TIMER,
        ])

    def test_timer_partial_unit_replacement_failure_restores_all_units(self):
        fx = self.make_timer_fixture()
        target = UNITS[2]
        env = fx["env"]
        env["FAKE_MV_FAIL_ON_SUFFIX"] = "/" + target
        env["FAKE_MV_FAIL_ONCE"] = "1"
        result = self.run_timer(fx)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        base = fx["base"]
        self.assertEqual(snapshot_dir(fx["systemd"]), self.old_snapshot())
        self.assertEqual(self.loaded_snapshot(), self.old_snapshot())
        self.assertFalse(self.fake_active(RECOVERY))
        self.assertFalse(self.fake_active(TIMER))
        self.assertFalse(self.fake_enabled(TIMER))
        self.assertFalse((base / ".update-hold").exists())
        self.assert_timer_backup(base)
        self.assertTrue((self.fake_state / "mv-failed").exists())
        log = self.read_log(base)
        self.assertIn("unit replacement or verification failed at " + target, log)
        self.assertIn("previous unit files restored; daemon-reload and service state verified", log)
        mutating = [c for c in self.calls() if c["key"].split(":")[0] in {"start", "stop", "enable", "disable"}]
        self.assertEqual(mutating, [])

    def test_timer_daemon_reload_failure_restores_files_reloads_and_verifies(self):
        fx = self.make_timer_fixture()
        fx["env"]["FAKE_SYSTEMCTL_RULES"] = json.dumps({"daemon-reload": {"fail_at": [1]}})
        result = self.run_timer(fx)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        base = fx["base"]
        self.assertEqual(snapshot_dir(fx["systemd"]), self.old_snapshot())
        self.assertEqual(self.loaded_snapshot(), self.old_snapshot())
        self.assertFalse(self.fake_active(RECOVERY))
        self.assertFalse(self.fake_active(TIMER))
        self.assertFalse(self.fake_enabled(TIMER))
        self.assertFalse((base / ".update-hold").exists())
        self.assert_timer_backup(base)
        reloads = [c for c in self.calls() if c["key"] == "daemon-reload"]
        self.assertEqual([c["result"] for c in reloads], [1, 0])
        log = self.read_log(base)
        self.assertIn("daemon-reload failed after unit replacement; restoring backup", log)
        self.assertIn("previous unit files restored; daemon-reload and service state verified", log)

    def test_timer_rollback_failure_retains_backup_and_pauses_updates(self):
        fx = self.make_timer_fixture()
        fx["env"]["FAKE_SYSTEMCTL_RULES"] = json.dumps({
            "start:" + RECOVERY: {"fail_at": [1]},
            "daemon-reload": {"fail_at": [2]},
        })
        result = self.run_timer(fx)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        base = fx["base"]
        # Files were restored, but systemd never accepted the restored configuration.
        self.assertEqual(snapshot_dir(fx["systemd"]), self.old_snapshot())
        self.assertEqual(self.loaded_snapshot(), self.new_snapshot())
        self.assertFalse(self.fake_active(RECOVERY))
        self.assertFalse(self.fake_active(TIMER))
        self.assertFalse(self.fake_enabled(TIMER))
        self.assertTrue((base / ".update-hold").is_file())
        self.assertFalse((base / ".update-stop-recovery").exists())
        backup = self.assert_timer_backup(base)
        reloads = [c for c in self.calls() if c["key"] == "daemon-reload"]
        self.assertEqual([c["result"] for c in reloads], [0, 1])
        log = self.read_log(base)
        self.assertIn("timer rollback: daemon-reload failed", log)
        self.assertIn("ROLLBACK FAILED: backup retained at " + str(backup), log)
        self.assertIn("automatic updates paused (.update-hold)", log)

    def test_timer_enable_failure_undoes_started_recovery_before_reload(self):
        fx = self.make_timer_fixture()
        fx["env"]["FAKE_SYSTEMCTL_RULES"] = json.dumps({
            "enable:" + TIMER: {"fail_at": [1]},
        })
        result = self.run_timer(fx)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        base = fx["base"]
        self.assertEqual(snapshot_dir(fx["systemd"]), self.old_snapshot())
        self.assertEqual(self.loaded_snapshot(), self.old_snapshot())
        self.assertFalse(self.fake_active(RECOVERY))
        self.assertFalse(self.fake_active(TIMER))
        self.assertFalse(self.fake_enabled(TIMER))
        self.assertFalse((base / ".update-hold").exists())
        self.assert_timer_backup(base)
        log = self.read_log(base)
        self.assertIn("enable " + TIMER + " failed; restoring backup", log)
        self.assertIn("previous unit files restored; daemon-reload and service state verified", log)
        self.assertTrue(any(c["key"] == "stop:" + RECOVERY and c["result"] == 0 for c in self.calls()))

    def test_timer_start_failure_after_effect_stops_and_disables_timer(self):
        fx = self.make_timer_fixture()
        fx["env"]["FAKE_SYSTEMCTL_RULES"] = json.dumps({
            "start:" + TIMER: {"fail_at": [1], "apply_effect": True},
        })
        result = self.run_timer(fx)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        base = fx["base"]
        self.assertEqual(snapshot_dir(fx["systemd"]), self.old_snapshot())
        self.assertEqual(self.loaded_snapshot(), self.old_snapshot())
        self.assertFalse(self.fake_active(RECOVERY))
        self.assertFalse(self.fake_active(TIMER))
        self.assertFalse(self.fake_enabled(TIMER))
        self.assertFalse((base / ".update-hold").exists())
        self.assert_timer_backup(base)
        log = self.read_log(base)
        self.assertIn("start " + TIMER + " failed; restoring backup", log)
        self.assertIn("previous unit files restored; daemon-reload and service state verified", log)
        stopped = [c for c in self.calls() if c["key"] == "stop:" + TIMER]
        self.assertEqual(len(stopped), 1)
        self.assertEqual(stopped[0]["result"], 0)
        disabled = [c for c in self.calls() if c["key"] == "disable:" + TIMER]
        self.assertEqual(len(disabled), 1)
        self.assertEqual(disabled[0]["result"], 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
