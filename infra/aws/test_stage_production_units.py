"""Production unit preparation is tested without SSH or service changes."""
import configparser
import contextlib
import io
import json
import subprocess
import tempfile
from pathlib import Path
import unittest
from unittest.mock import patch

import stage_production_units as stage


class ProductionUnitPreparationTest(unittest.TestCase):
    def test_imported_http_timers_are_overridden_without_changing_other_service_policies(self):
        names = ["proclaws.service", "proclaws-api-2.service", "vendistri-realtime.service"]
        units = {name: {"text": "[Service]\nUser=akatary\nMemoryMax=1G\nCPUQuota=150%\nRestart=always\nRuntimeMaxSec=4h\nEnvironmentFile=/etc/proclaws/aws-kms.env\n",
                        "properties": {"RuntimeMaxUSec": "4h"}} for name in names}
        def command(args, **kwargs):
            if isinstance(json.loads(kwargs["input"]), list):
                return subprocess.CompletedProcess(args, 0, json.dumps(units), "")
            prepared = json.loads(kwargs["input"])
            for name in names:
                config = configparser.ConfigParser(strict=False, interpolation=None)
                config.read_string("\n".join(line.strip() for line in prepared[name]["text"].splitlines()))
                service = config["Service"]
                self.assertEqual(service["RuntimeMaxSec"], "4h" if name == "vendistri-realtime.service" else "infinity")
                for key, value in [("MemoryMax", "1G"), ("CPUQuota", "150%"), ("Restart", "always")]:
                    self.assertEqual(service[key], value)
                self.assertNotIn("EnvironmentFile=", prepared[name]["text"])
                self.assertIn("DJANGO_SETTINGS_MODULE=vendistri_production", prepared[name]["text"])
                self.assertEqual(prepared[name]["text"].count("RuntimeMaxSec="), 1)
            return subprocess.CompletedProcess(args, 0, json.dumps({"units_installed_or_started": False}), "")
        with tempfile.TemporaryDirectory() as directory, patch.object(stage, "SCRATCH", Path(directory)), patch.object(stage.subprocess, "run", side_effect=command) as run, contextlib.redirect_stdout(io.StringIO()):
            stage.main()
            self.assertEqual(len(list(Path(directory).glob("midnight-production-units-*.json"))), 2)
        self.assertEqual(run.call_count, 3)  # One source read; two prepared payloads, all mocked.

    def test_inline_credentials_still_block_preparation(self):
        source = {"proclaws.service": {"text": "[Service]\nEnvironment=AWS_SECRET_ACCESS_KEY=fixture\n", "properties": {}}}
        with patch.object(stage.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, json.dumps(source), "")) as run:
            with self.assertRaisesRegex(RuntimeError, "inline AWS credentials"):
                stage.main()
        self.assertEqual(run.call_count, 1)


if __name__ == "__main__":
    unittest.main()
