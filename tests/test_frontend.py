"""Unit tests for the static frontend JavaScript.

Loads ``status/js/serverstatus.js`` in Node with minimal browser/jQuery
stubs and exercises its pure formatting helpers. These are fast mock
tests: no browser, no server, no network. They are skipped when Node is
not installed.

Regression: ``bytesToSize()`` used to return the raw float for values
below 1 KiB, so the 24h history summary could render a traffic average
as "244.7581475128645 B/s" instead of "244.8 B/s".
"""

import json
import shutil
import subprocess
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
APP_JS = REPO_ROOT / "status" / "js" / "serverstatus.js"
HAS_NODE = shutil.which("node") is not None

# Minimal stubs so serverstatus.js can load outside a browser: the script
# touches window/document at the top level and starts polling through
# jQuery and setInterval. argv[1] is the script path, argv[2] the JSON
# array of bytesToSize() argument lists to evaluate.
NODE_LOADER = r"""
const fs = require("fs");
const vm = require("vm");

globalThis.window = {};
globalThis.document = {
	cookie: "",
	getElementsByTagName: function() { return []; },
	querySelectorAll: function() { return []; },
};
const noop = function() {};
globalThis.$ = function() { return { html: noop, remove: noop, append: noop, each: noop }; };
globalThis.$.getJSON = function() { return { fail: noop }; };
globalThis.setInterval = noop;

vm.runInThisContext(fs.readFileSync(process.argv[1], "utf8"), { filename: process.argv[1] });

const results = JSON.parse(process.argv[2]).map(function(call) {
	return bytesToSize.apply(null, call);
});
process.stdout.write(JSON.stringify(results));
"""

BYTES_TO_SIZE_CASES = [
	# (arguments, expected output)
	([244.7581475128645, 1], "244.8 B"),  # the reported B/s display bug
	([429.7632933104631, 1], "429.8 B"),
	([512, 0], "512 B"),
	([0, 2], "0.00 B"),
	([1024, 1], "1.0 KiB"),
	([5 * 1024 * 1024, 2], "5.00 MiB"),
	([3 * 1024 ** 4, 2], "3.00 TiB"),
	([1500, 1, 1], "1.5 KB"),  # SI units
	([244.7581475128645, 1, 1], "244.8 B"),
]


@unittest.skipUnless(HAS_NODE, "node is not installed")
class BytesToSizeTest(unittest.TestCase):
	def _run(self, calls):
		proc = subprocess.run(
			["node", "-e", NODE_LOADER, str(APP_JS), json.dumps(calls)],
			capture_output=True, text=True, timeout=30,
		)
		self.assertEqual(proc.returncode, 0, proc.stderr)
		return json.loads(proc.stdout)

	def test_sub_kibibyte_values_are_rounded_not_raw(self):
		# Regression: the 24h summary used to print the full float, e.g.
		# "Traffic avg ... 244.7581475128645 B/s".
		results = self._run([[244.7581475128645, 1], [429.7632933104631, 1]])
		self.assertEqual(results, ["244.8 B", "429.8 B"])

	def test_formats_all_units(self):
		results = self._run([call for call, _ in BYTES_TO_SIZE_CASES])
		for (call, expected), got in zip(BYTES_TO_SIZE_CASES, results):
			with self.subTest(bytesToSize_args=call):
				self.assertEqual(got, expected)



NODE_SUMMARY_LOADER = r"""
const fs = require("fs");
const vm = require("vm");

globalThis.window = {};
globalThis.document = {
	cookie: "",
	getElementsByTagName: function() { return []; },
	querySelectorAll: function() { return []; },
};
const noop = function() {};
globalThis.$ = function() { return { html: noop, remove: noop, append: noop, each: noop }; };
globalThis.$.getJSON = function() { return { fail: noop }; };
globalThis.setInterval = noop;

vm.runInThisContext(fs.readFileSync(process.argv[1], "utf8"), { filename: process.argv[1] });

const summary = { textContent: "" };
const ExpandRow = {
	find: function(selector) { return selector === "#expand_history_summary" ? [summary] : []; },
};
updateHistory(ExpandRow, JSON.parse(process.argv[2]));
process.stdout.write(summary.textContent);
"""


@unittest.skipUnless(HAS_NODE, "node is not installed")
class HistorySummaryTest(unittest.TestCase):
	def _summary(self, history):
		server = {"history": history}
		proc = subprocess.run(
			["node", "-e", NODE_SUMMARY_LOADER, str(APP_JS), json.dumps(server)],
			capture_output=True, text=True, timeout=30,
		)
		self.assertEqual(proc.returncode, 0, proc.stderr)
		return proc.stdout

	def test_downsampled_samples_are_weighted_by_span(self):
		# Weights: 60s, 300s (5-minute sample), 60s (last sample).
		# Unweighted CPU average would be 40.0%; weighted is 22.9%.
		history = [
			{"t": 1000, "cpu": 10, "network_rx": 100, "network_tx": 0, "delay": -1},
			{"t": 1060, "cpu": 10, "network_rx": 100, "network_tx": 0, "delay": -1},
			{"t": 1360, "cpu": 100, "network_rx": 1000, "network_tx": 0, "delay": -1},
		]
		summary = self._summary(history)
		self.assertIn("CPU avg 22.9%", summary)
		self.assertIn("Traffic avg \u2193 228.6 B/s", summary)
		self.assertIn("\u2248 93.75 KiB total", summary)

	def test_uniform_minute_samples_keep_plain_averages(self):
		history = [
			{"t": 1000, "cpu": 10, "network_rx": 100, "network_tx": 0, "delay": -1},
			{"t": 1060, "cpu": 20, "network_rx": 200, "network_tx": 0, "delay": -1},
			{"t": 1120, "cpu": 30, "network_rx": 300, "network_tx": 0, "delay": -1},
		]
		summary = self._summary(history)
		self.assertIn("CPU avg 20.0%", summary)
		self.assertIn("Traffic avg \u2193 200.0 B/s", summary)
		self.assertIn("\u2248 35.16 KiB total", summary)


if __name__ == "__main__":
	unittest.main()
