// serverstatus.js
var error = 0;
var d = 0;
var server_status = new Array();
var server_samples = new Array(); // index -> "samples" URL from the latest stats.json poll
var polling = false;

function timeSince(date) {
	if(date == 0)
		return "never.";

	var seconds = Math.floor((new Date() - date) / 1000);
	var interval = Math.floor(seconds / 31536000);

	if (interval > 1)
		return interval + " years ago.";
	interval = Math.floor(seconds / 2592000);
	if (interval > 1)
		return interval + " months ago.";
	interval = Math.floor(seconds / 86400);
	if (interval > 1)
		return interval + " days ago.";
	interval = Math.floor(seconds / 3600);
	if (interval > 1)
		return interval + " hours ago.";
	interval = Math.floor(seconds / 60);
	if (interval > 1)
		return interval + " minutes ago.";
	/*if(Math.floor(seconds) >= 5)
		return Math.floor(seconds) + " seconds";*/
	else
		return "a few seconds ago.";
}

function bytesToSize(bytes, precision, si)
{
	var ret;
	si = typeof si !== 'undefined' ? si : 0;
	if(si != 0) {
		var kilobyte = 1000;
		var megabyte = kilobyte * 1000;
		var gigabyte = megabyte * 1000;
		var terabyte = gigabyte * 1000;
	} else {
		var kilobyte = 1024;
		var megabyte = kilobyte * 1024;
		var gigabyte = megabyte * 1024;
		var terabyte = gigabyte * 1024;
	}

	if ((bytes >= 0) && (bytes < kilobyte)) {
		return bytes.toFixed(precision) + ' B';

	} else if ((bytes >= kilobyte) && (bytes < megabyte)) {
		ret = (bytes / kilobyte).toFixed(precision) + ' K';

	} else if ((bytes >= megabyte) && (bytes < gigabyte)) {
		ret = (bytes / megabyte).toFixed(precision) + ' M';

	} else if ((bytes >= gigabyte) && (bytes < terabyte)) {
		ret = (bytes / gigabyte).toFixed(precision) + ' G';

	} else if (bytes >= terabyte) {
		ret = (bytes / terabyte).toFixed(precision) + ' T';

	} else {
		return bytes + ' B';
	}
	if(si != 0) {
		return ret + 'B';
	} else {
		return ret + 'iB';
	}
}

// --- 24h history: stats.json carries only a "samples" URL per server.
//     The samples (1 per minute for the last hour, then 5-minute averages)
//     are fetched from that file when a row is expanded. ---
function formatDelay(delayMs) {
	if (!isFinite(delayMs) || delayMs < 0)
		return "–";
	return delayMs < 1000 ? Math.round(delayMs) + " ms" : (delayMs / 1000).toFixed(2) + " s";
}

function historySamples(history) {
	if (!Array.isArray(history))
		return [];
	var samples = [];
	var seen = {};
	for (var i = 0; i < history.length; i++) {
		var s = history[i];
		if (!s || !isFinite(s.t) || !isFinite(s.cpu) || !isFinite(s.network_rx) || !isFinite(s.network_tx))
			continue;
		seen[s.t] = { t: s.t, cpu: s.cpu, network_rx: s.network_rx, network_tx: s.network_tx,
			delay: isFinite(s.delay) ? s.delay : -1 };
	}
	for (var t in seen)
		samples.push(seen[t]);
	samples.sort(function(a, b) { return a.t - b.t; });
	return samples;
}

function drawHistoryChart(canvas, samples, kind) {
	var width = canvas.clientWidth, height = canvas.clientHeight;
	if (!width || !height)
		return; // collapsed row: redrawn on the next poll once expanded
	var dpr = window.devicePixelRatio || 1;
	if (canvas.width !== Math.round(width * dpr) || canvas.height !== Math.round(height * dpr)) {
		canvas.width = Math.round(width * dpr);
		canvas.height = Math.round(height * dpr);
	}
	var ctx = canvas.getContext("2d");
	ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
	ctx.clearRect(0, 0, width, height);
	var now = Math.floor(Date.now() / 1000);
	var start = now - 24 * 3600;
	var visible = samples.filter(function(s) { return s.t >= start && s.t <= now; });
	if (!visible.length) {
		ctx.fillStyle = "#888";
		ctx.font = "12px sans-serif";
		ctx.fillText(kind === "cpu" ? "No CPU history yet" : kind === "delay" ? "No delay history yet" : "No traffic history yet", 8, height / 2);
		return;
	}
	var left = 48, right = 8, top = 8, bottom = 20;
	var plotW = width - left - right, plotH = height - top - bottom;
	var maxValue = kind === "cpu" ? 100 : 1;
	if (kind === "traffic") {
		visible.forEach(function(s) {
			maxValue = Math.max(maxValue, s.network_rx, s.network_tx);
		});
		maxValue = Math.ceil(maxValue * 1.1);
	} else if (kind === "delay") {
		visible.forEach(function(s) {
			if (s.delay >= 0)
				maxValue = Math.max(maxValue, s.delay);
		});
		maxValue = Math.ceil(maxValue * 1.1);
	}
	var xFor = function(t) { return left + (t - start) / (24 * 3600) * plotW; };
	var yFor = function(v) { return top + plotH - (v / maxValue) * plotH; };
	ctx.font = "10px sans-serif";
	// gridlines + y labels
	var steps = kind === "cpu" ? 4 : 3;
	for (var g = 0; g <= steps; g++) {
		var value = maxValue * g / steps;
		var y = yFor(value);
		ctx.strokeStyle = "rgba(128,128,128,0.35)";
		ctx.beginPath(); ctx.moveTo(left, y); ctx.lineTo(width - right, y); ctx.stroke();
		ctx.fillStyle = "#888";
		ctx.fillText(kind === "cpu" ? value + "%" : kind === "delay" ? formatDelay(value) : bytesToSize(value, 0) + "/s", 4, y + 3);
	}
	// x labels every 6 hours
	var firstTick = Math.floor(start / (6 * 3600)) * 6 * 3600;
	for (var tick = firstTick; tick <= now; tick += 6 * 3600) {
		var d = new Date(tick * 1000);
		ctx.fillStyle = "#888";
		ctx.fillText(("0" + d.getHours()).slice(-2) + ":00", xFor(tick) - 12, height - 6);
	}
	function trace(getValue, color, fill) {
		ctx.strokeStyle = color;
		ctx.lineWidth = 1.5;
		ctx.beginPath();
		var penDown = false, prevT = 0;
		for (var i = 0; i < visible.length; i++) {
			var val = getValue(visible[i]);
			if (val === null || !isFinite(val)) { // unknown sample (e.g. no delay reported): break the line
				penDown = false;
				continue;
			}
			var x = xFor(visible[i].t), y = yFor(val);
			if (!penDown || visible[i].t - prevT > 300) { // gap: do not bridge offline periods
				if (fill) { ctx.moveTo(x, top + plotH); ctx.lineTo(x, y); }
				else ctx.moveTo(x, y);
				penDown = true;
			} else {
				ctx.lineTo(x, y);
			}
			prevT = visible[i].t;
		}
		ctx.stroke();
		if (fill) {
			ctx.lineTo(xFor(visible[visible.length - 1].t), top + plotH);
			ctx.closePath();
			ctx.fillStyle = fill;
			ctx.fill();
		}
	}
	if (kind === "cpu")
		trace(function(s) { return s.cpu; }, "#36a2eb", "rgba(54,162,235,0.15)");
	else if (kind === "delay")
		trace(function(s) { return s.delay >= 0 ? s.delay : null; }, "#9b59b6", null);
	else {
		trace(function(s) { return s.network_rx; }, "#28a745", null);
		trace(function(s) { return s.network_tx; }, "#e67e22", null);
	}
}

function updateHistory(ExpandRow, history) {
	var samples = historySamples(history);
	var summary = ExpandRow.find("#expand_history_summary")[0];
	if (summary) {
		if (!samples.length) {
			summary.textContent = "24h history: no samples yet — data appears after the first update and fills in per minute.";
		} else {
			var cpuSum = 0, cpuMax = 0, rxSum = 0, txSum = 0, trafficTotal = 0;
			var delaySum = 0, delayMax = 0, delayWeight = 0, weightTotal = 0;
			// Weight each sample by the span it represents: the gap to the
			// next sample (capped at a 5-minute bucket), so the recent
			// 1-minute samples do not outweigh the older 5-minute ones.
			samples.forEach(function(s, i) {
				var weight = i + 1 < samples.length ? Math.min(samples[i + 1].t - s.t, 300) : 60;
				weightTotal += weight;
				cpuSum += s.cpu * weight; cpuMax = Math.max(cpuMax, s.cpu);
				rxSum += s.network_rx * weight; txSum += s.network_tx * weight;
				trafficTotal += (s.network_rx + s.network_tx) * weight;
				if (s.delay >= 0) { delaySum += s.delay * weight; delayMax = Math.max(delayMax, s.delay); delayWeight += weight; }
			});
			var hours = ((samples[samples.length - 1].t - samples[0].t) / 3600).toFixed(1);
			summary.textContent = "Last 24h (" + samples.length + " sample" + (samples.length === 1 ? "" : "s") +
				", covering " + hours + "h): CPU avg " + (cpuSum / weightTotal).toFixed(1) + "%, peak " + cpuMax.toFixed(1) +
				"% · Traffic avg ↓ " + bytesToSize(rxSum / weightTotal, 1) + "/s, ↑ " + bytesToSize(txSum / weightTotal, 1) +
				"/s · ≈ " + bytesToSize(trafficTotal, 2) + " total · Delay (one-way) " +
				(delayWeight ? "avg " + formatDelay(delaySum / delayWeight) + ", peak " + formatDelay(delayMax) : "–");
		}
	}
	var cpuCanvas = ExpandRow.find("#expand_cpu_chart")[0];
	if (cpuCanvas) drawHistoryChart(cpuCanvas, samples, "cpu");
	var trafficCanvas = ExpandRow.find("#expand_traffic_chart")[0];
	if (trafficCanvas) drawHistoryChart(trafficCanvas, samples, "traffic");
	var delayCanvas = ExpandRow.find("#expand_delay_chart")[0];
	if (delayCanvas) drawHistoryChart(delayCanvas, samples, "delay");
}

// Fetch one server's samples and draw its charts. Only called when a row
// is expanded (or refreshed while it stays expanded); collapsed rows
// never download their samples.
function fetchHistory(ExpandRow, index) {
	var url = server_samples[index];
	if (!url)
		return;
	$.getJSON(url, function(data) {
		if (data && Array.isArray(data.history))
			updateHistory(ExpandRow, data.history);
	}).fail(function() {
		var summary = ExpandRow.find("#expand_history_summary")[0];
		if (summary)
			summary.textContent = "24h history: failed to load samples.";
	});
}

// Fetch samples the moment Bootstrap expands a row.
$("#servers").on("shown.bs.collapse", ".collapse", function() {
	var match = /^rt(\d+)$/.exec(this.id);
	if (match)
		fetchHistory($("#servers #rt" + match[1]), parseInt(match[1], 10));
});

function uptime() {
	if (polling)
		return;
	polling = true;
	$.getJSON("json/stats.json", function(result) {
		polling = false;
		if (!result || !Array.isArray(result.servers))
			return;
		$("#loading-notice").remove();
		if(result.reload)
			setTimeout(function() { location.reload() }, 1000);

		for (var i = 0; i < result.servers.length; i++) {
			var TableRow = $("#servers tr#r" + i);
			var ExpandRow = $("#servers #rt" + i);
			var hack; // fuck CSS for making me do this
			if(i%2) hack="odd"; else hack="even";
			if (!TableRow.length) {
				$("#servers").append(
					"<tr id=\"r" + i + "\" data-bs-toggle=\"collapse\" data-bs-target=\"#rt" + i + "\" class=\"accordion-toggle " + hack + "\">" +
						"<td id=\"online4\"><div class=\"progress\"><div style=\"width: 100%;\" class=\"progress-bar bg-warning\"><small>Loading</small></div></div></td>" +
						"<td id=\"online6\"><div class=\"progress\"><div style=\"width: 100%;\" class=\"progress-bar bg-warning\"><small>Loading</small></div></div></td>" +
						"<td id=\"name\">Loading...</td>" +
						"<td id=\"type\">Loading...</td>" +
						"<td id=\"host\">Loading...</td>" +
						"<td id=\"location\">Loading...</td>" +
						"<td id=\"uptime\">Loading...</td>" +
						"<td id=\"load\">Loading...</td>" +
						"<td id=\"network\">Loading...</td>" +
						"<td id=\"traffic\">Loading...</td>" +
						"<td id=\"delay\">Loading...</td>" +
						"<td id=\"traffic_rst_day\">Loading...</td>" +
						"<td id=\"cpu\"><div class=\"progress\"><div style=\"width: 100%;\" class=\"progress-bar progress-bar-striped progress-bar-animated bg-warning\"><small>Loading...</small></div></div></td>" +
						"<td id=\"memory\"><div class=\"progress\"><div style=\"width: 100%;\" class=\"progress-bar progress-bar-striped progress-bar-animated bg-warning\"><small>Loading...</small></div></div></td>" +
						"<td id=\"hdd\"><div class=\"progress\"><div style=\"width: 100%;\" class=\"progress-bar progress-bar-striped progress-bar-animated bg-warning\"><small>Loading...</small></div></div></td>" +
					"</tr>" +
					"<tr class=\"expandRow " + hack + "\"><td colspan=\"15\"><div class=\"accordian-body collapse\" id=\"rt" + i + "\">" +
						"<div id=\"expand_mem\">Loading...</div>" +
						"<div id=\"expand_swap\">Loading...</div>" +
						"<div id=\"expand_hdd\">Loading...</div>" +
						"<div id=\"expand_custom\">Loading...</div>" +
						"<div id=\"expand_history\"><div id=\"expand_history_summary\">24h history: Loading...</div>" +
							"<canvas id=\"expand_cpu_chart\" height=\"120\" aria-label=\"CPU usage, last 24 hours\"></canvas>" +
							"<canvas id=\"expand_traffic_chart\" height=\"120\" aria-label=\"Traffic, last 24 hours\"></canvas>" +
							"<canvas id=\"expand_delay_chart\" height=\"120\" aria-label=\"One-way delay, last 24 hours\"></canvas>" +
							"<div id=\"expand_history_legend\">CPU % · Traffic bytes/sec: <span style=\"color:#28a745\">↓ download</span>, <span style=\"color:#e67e22\">↑ upload</span> · <span style=\"color:#9b59b6\">Delay</span>: one-way, client → server</div>" +
						"</div>" +
					"</div></td></tr>"
				);
				TableRow = $("#servers tr#r" + i);
				ExpandRow = $("#servers #rt" + i);
				server_status[i] = true;
			}
			TableRow = TableRow[0];
			if(error) {
				TableRow.setAttribute("data-bs-target", "#rt" + i);
				server_status[i] = true;
			}

			// Online4
			if (result.servers[i].online4) {
				TableRow.children["online4"].children[0].children[0].className = "progress-bar bg-success";
				TableRow.children["online4"].children[0].children[0].innerHTML = "<small>Up</small>";
			} else {
				TableRow.children["online4"].children[0].children[0].className = "progress-bar bg-danger";
				TableRow.children["online4"].children[0].children[0].innerHTML = "<small>Down</small>";
			}

			// Online6
			if (result.servers[i].online6) {
				TableRow.children["online6"].children[0].children[0].className = "progress-bar bg-success";
				TableRow.children["online6"].children[0].children[0].innerHTML = "<small>Up</small>";
			} else {
				TableRow.children["online6"].children[0].children[0].className = "progress-bar bg-danger";
				TableRow.children["online6"].children[0].children[0].innerHTML = "<small>Down</small>";
			}

			// Name
			TableRow.children["name"].textContent = result.servers[i].name;

			// Type
			TableRow.children["type"].textContent = result.servers[i].type;

			// Host
			TableRow.children["host"].textContent = result.servers[i].host;

			// Location
			TableRow.children["location"].textContent = result.servers[i].location;
			// Samples are fetched on demand from this URL (see fetchHistory).
			server_samples[i] = result.servers[i].samples;
			if (!result.servers[i].online4 && !result.servers[i].online6) {
				if (server_status[i]) {
					TableRow.children["uptime"].innerHTML = "–";
					TableRow.children["load"].innerHTML = "–";
					TableRow.children["network"].innerHTML = "–";
					TableRow.children["traffic"].innerHTML = "–";
					TableRow.children["delay"].innerHTML = "–";
					TableRow.children["traffic_rst_day"].innerHTML = "–"
					TableRow.children["cpu"].children[0].children[0].className = "progress-bar bg-danger";
					TableRow.children["cpu"].children[0].children[0].style.width = "100%";
					TableRow.children["cpu"].children[0].children[0].innerHTML = "<small>Down</small>";
					TableRow.children["memory"].children[0].children[0].className = "progress-bar bg-danger";
					TableRow.children["memory"].children[0].children[0].style.width = "100%";
					TableRow.children["memory"].children[0].children[0].innerHTML = "<small>Down</small>";
					TableRow.children["hdd"].children[0].children[0].className = "progress-bar bg-danger";
					TableRow.children["hdd"].children[0].children[0].style.width = "100%";
					TableRow.children["hdd"].children[0].children[0].innerHTML = "<small>Down</small>";
					// Stay expandable: whether samples exist is only known
					// once the row is expanded and its samples are fetched.
					TableRow.setAttribute("data-bs-target", "#rt" + i);
					server_status[i] = true;
				}
			} else {
				if (!server_status[i]) {
					TableRow.setAttribute("data-bs-target", "#rt" + i);
					server_status[i] = true;
				}

				// Uptime
				TableRow.children["uptime"].textContent = result.servers[i].uptime;

				// Load
				if(result.servers[i].load == -1) {
					TableRow.children["load"].innerHTML = "–";
				} else {
					TableRow.children["load"].textContent = result.servers[i].load.toFixed(2);
				}

				// Network
				var netstr = "";
				if(result.servers[i].network_rx < 1000)
					netstr += result.servers[i].network_rx.toFixed(0) + "B";
				else if(result.servers[i].network_rx < 1000*1000)
					netstr += (result.servers[i].network_rx/1000).toFixed(0) + "K";
				else
					netstr += (result.servers[i].network_rx/1000/1000).toFixed(1) + "M";
				netstr += "|"
				if(result.servers[i].network_tx < 1000)
					netstr += result.servers[i].network_tx.toFixed(0) + "B";
				else if(result.servers[i].network_tx < 1000*1000)
					netstr += (result.servers[i].network_tx/1000).toFixed(0) + "K";
				else
					netstr += (result.servers[i].network_tx/1000/1000).toFixed(1) + "M";
				TableRow.children["network"].textContent = netstr;

				// Traffic
				var trafficstr = "";
				if(result.servers[i].network_in < 1024)
					trafficstr += result.servers[i].network_in.toFixed(0) + "B";
				else if(result.servers[i].network_in < 1024*1024)
					trafficstr += (result.servers[i].network_in/1024).toFixed(0) + "K";
				else if(result.servers[i].network_in < 1024*1024*1024)
					trafficstr += (result.servers[i].network_in/1024/1024).toFixed(1) + "M";
				else if(result.servers[i].network_in < 1024*1024*1024*1024)
					trafficstr += (result.servers[i].network_in/1024/1024/1024).toFixed(2) + "G";
				else
					trafficstr += (result.servers[i].network_in/1024/1024/1024/1024).toFixed(3) + "T";
				trafficstr += "|"
				if(result.servers[i].network_out < 1024)
					trafficstr += result.servers[i].network_out.toFixed(0) + "B";
				else if(result.servers[i].network_out < 1024*1024)
					trafficstr += (result.servers[i].network_out/1024).toFixed(0) + "K";
				else if(result.servers[i].network_out < 1024*1024*1024)
					trafficstr += (result.servers[i].network_out/1024/1024).toFixed(1) + "M";
				else if(result.servers[i].network_out < 1024*1024*1024*1024)
					trafficstr += (result.servers[i].network_out/1024/1024/1024).toFixed(2) + "G";
				else
					trafficstr += (result.servers[i].network_out/1024/1024/1024/1024).toFixed(3) + "T";
				TableRow.children["traffic"].textContent = trafficstr;

				// Traffic reset Day
				TableRow.children["traffic_rst_day"].textContent = result.servers[i].traffic_rst_day.toFixed(0);

				// Delay (one-way, client -> server; -1 = client did not report a timestamp)
				TableRow.children["delay"].textContent = formatDelay(result.servers[i].delay);

				// CPU
				if (result.servers[i].cpu >= 90)
					TableRow.children["cpu"].children[0].children[0].className = "progress-bar bg-danger";
				else if (result.servers[i].cpu >= 80)
					TableRow.children["cpu"].children[0].children[0].className = "progress-bar bg-warning";
				else
					TableRow.children["cpu"].children[0].children[0].className = "progress-bar bg-success";
				TableRow.children["cpu"].children[0].children[0].style.width = result.servers[i].cpu + "%";
				TableRow.children["cpu"].children[0].children[0].textContent = result.servers[i].cpu + "%";

				// Memory
				var Mem = ((result.servers[i].memory_used/result.servers[i].memory_total)*100.0).toFixed(0);
				if (Mem >= 90)
					TableRow.children["memory"].children[0].children[0].className = "progress-bar bg-danger";
				else if (Mem >= 80)
					TableRow.children["memory"].children[0].children[0].className = "progress-bar bg-warning";
				else
					TableRow.children["memory"].children[0].children[0].className = "progress-bar bg-success";
				TableRow.children["memory"].children[0].children[0].style.width = Mem + "%";
				TableRow.children["memory"].children[0].children[0].textContent = Mem + "%";
				ExpandRow[0].children["expand_mem"].textContent = "Memory: " + bytesToSize(result.servers[i].memory_used*1024, 2) + " / " + bytesToSize(result.servers[i].memory_total*1024, 2);
				// Swap
				ExpandRow[0].children["expand_swap"].textContent = "Swap: " + bytesToSize(result.servers[i].swap_used*1024, 2) + " / " + bytesToSize(result.servers[i].swap_total*1024, 2);

				// HDD
				var HDD = ((result.servers[i].hdd_used/result.servers[i].hdd_total)*100.0).toFixed(0);
				if (HDD >= 90)
					TableRow.children["hdd"].children[0].children[0].className = "progress-bar bg-danger";
				else if (HDD >= 80)
					TableRow.children["hdd"].children[0].children[0].className = "progress-bar bg-warning";
				else
					TableRow.children["hdd"].children[0].children[0].className = "progress-bar bg-success";
				TableRow.children["hdd"].children[0].children[0].style.width = HDD + "%";
				TableRow.children["hdd"].children[0].children[0].textContent = HDD + "%";
				ExpandRow[0].children["expand_hdd"].textContent = "Disk: " + bytesToSize(result.servers[i].hdd_used*1024*1024, 2) + " / " + bytesToSize(result.servers[i].hdd_total*1024*1024, 2);

				// Custom
				if (result.servers[i].custom) {
					ExpandRow[0].children["expand_custom"].textContent = result.servers[i].custom
				} else {
					ExpandRow[0].children["expand_custom"].textContent = ""
				}
			}
			// Refresh samples only while the row is expanded; collapsed
			// rows fetch nothing until clicked.
			if (ExpandRow.hasClass("show"))
				fetchHistory(ExpandRow, i);
		};

		d = new Date(result.updated*1000);
		error = 0;
	}).fail(function(update_error) {
		polling = false;
		if (!error) {
			$("#servers > tr.accordion-toggle").each(function(i) {
				var TableRow = $("#servers tr#r" + i)[0];
				var ExpandRow = $("#servers #rt" + i);
				TableRow.children["online4"].children[0].children[0].className = "progress-bar bg-danger";
				TableRow.children["online4"].children[0].children[0].innerHTML = "<small>Error</small>";
				TableRow.children["online6"].children[0].children[0].className = "progress-bar bg-danger";
				TableRow.children["online6"].children[0].children[0].innerHTML = "<small>Error</small>";
				TableRow.children["uptime"].innerHTML = "<div class=\"progress\"><div style=\"width: 100%;\" class=\"progress-bar progress-bar-striped progress-bar-animated bg-danger\"><small>Error</small></div></div>";
				TableRow.children["load"].innerHTML = "<div class=\"progress\"><div style=\"width: 100%;\" class=\"progress-bar progress-bar-striped progress-bar-animated bg-danger\"><small>Error</small></div></div>";
				TableRow.children["network"].innerHTML = "<div class=\"progress\"><div style=\"width: 100%;\" class=\"progress-bar progress-bar-striped progress-bar-animated bg-danger\"><small>Error</small></div></div>";
				TableRow.children["traffic"].innerHTML = "<div class=\"progress\"><div style=\"width: 100%;\" class=\"progress-bar progress-bar-striped progress-bar-animated bg-danger\"><small>Error</small></div></div>";				TableRow.children["cpu"].children[0].children[0].className = "progress-bar bg-danger";
				TableRow.children["delay"].innerHTML = "<div class=\"progress\"><div style=\"width: 100%;\" class=\"progress-bar progress-bar-striped progress-bar-animated bg-danger\"><small>Error</small></div></div>";
				TableRow.children["traffic_rst_day"].innerHTML = "<div class=\"progress\"><div style=\"width: 100%;\" class=\"progress-bar progress-bar-striped progress-bar-animated bg-danger\"><small>Error</small></div></div>";				TableRow.children["cpu"].children[0].children[0].className = "progress-bar bg-danger";
				TableRow.children["cpu"].children[0].children[0].style.width = "100%";
				TableRow.children["cpu"].children[0].children[0].innerHTML = "<small>Error</small>";
				TableRow.children["memory"].children[0].children[0].className = "progress-bar bg-danger";
				TableRow.children["memory"].children[0].children[0].style.width = "100%";
				TableRow.children["memory"].children[0].children[0].innerHTML = "<small>Error</small>";
				TableRow.children["hdd"].children[0].children[0].className = "progress-bar bg-danger";
				TableRow.children["hdd"].children[0].children[0].style.width = "100%";
				TableRow.children["hdd"].children[0].children[0].innerHTML = "<small>Error</small>";
				if(ExpandRow.hasClass("show")) {
					bootstrap.Collapse.getOrCreateInstance(ExpandRow[0]).hide();
				}
				TableRow.setAttribute("data-bs-target", "");
				server_status[i] = false;
			});
		}
		error = 1;
		$("#updated").html("Update error.");
	});
}

function updateTime() {
	if (!error)
		$("#updated").html("Last updated: " + timeSince(d));
}

uptime();
updateTime();
setInterval(uptime, 2000);
setInterval(updateTime, 500);


// styleswitcher.js
function setActiveStyleSheet(title) {
	var i, a, main;
	for(i=0; (a = document.getElementsByTagName("link")[i]); i++) {
		if(a.getAttribute("rel").indexOf("style") != -1 && a.getAttribute("title")) {
			a.disabled = true;
			if(a.getAttribute("title") == title) a.disabled = false;
		}
	}
}

function getActiveStyleSheet() {
	var i, a;
	for(i=0; (a = document.getElementsByTagName("link")[i]); i++) {
		if(a.getAttribute("rel").indexOf("style") != -1 && a.getAttribute("title") && !a.disabled)
			return a.getAttribute("title");
	}
	return null;
}

function getPreferredStyleSheet() {
	var i, a;
	for(i=0; (a = document.getElementsByTagName("link")[i]); i++) {
		if(a.getAttribute("rel").indexOf("style") != -1	&& a.getAttribute("rel").indexOf("alt") == -1 && a.getAttribute("title"))
			return a.getAttribute("title");
	}
return null;
}

function createCookie(name,value,days) {
	if (days) {
		var date = new Date();
		date.setTime(date.getTime()+(days*24*60*60*1000));
		var expires = "; expires="+date.toGMTString();
	}
	else expires = "";
	document.cookie = name+"="+value+expires+"; path=/";
}

function readCookie(name) {
	var nameEQ = name + "=";
	var ca = document.cookie.split(';');
	for(var i=0;i < ca.length;i++) {
		var c = ca[i];
		while (c.charAt(0)==' ')
			c = c.substring(1,c.length);
		if (c.indexOf(nameEQ) == 0)
			return c.substring(nameEQ.length,c.length);
	}
	return null;
}

window.onload = function(e) {
	var cookie = readCookie("style");
	var title = cookie ? cookie : getPreferredStyleSheet();
	setActiveStyleSheet(title);
}

window.onunload = function(e) {
	var title = getActiveStyleSheet();
	createCookie("style", title, 365);
}

var cookie = readCookie("style");
var title = cookie ? cookie : getPreferredStyleSheet();
setActiveStyleSheet(title);

document.querySelectorAll("[data-style]").forEach(function(link) {
	link.addEventListener("click", function(event) {
		event.preventDefault();
		setActiveStyleSheet(link.getAttribute("data-style"));
	});
});
