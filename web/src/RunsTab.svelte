<!-- SPDX-License-Identifier: MIT -->
<script>
  import { onMount } from 'svelte';

  let { name = null, onOpen, onBack, status = null } = $props();

  const COLORS = ['#6366f1', '#22c55e', '#f59e0b', '#ef4444', '#06b6d4', '#a855f7'];
  const METRICS = [
    { id: 'read', label: 'Game wait / read', unit: 'µs', scale: 1000 },
    { id: 'pack', label: 'Pack job', unit: 'µs', scale: 1000 },
    { id: 'disk', label: 'Disk read', unit: 'µs', scale: 1000 },
    { id: 'cache', label: 'Cache hit rate', unit: '%', scale: 1 },
    { id: 'posix_max', label: 'Worst posix read', unit: 'ms', scale: 1000000 },
    { id: 'queue_max', label: 'Worst pread queue', unit: 'ms', scale: 1000000 },
  ].map((metric, index) => ({ ...metric, color: COLORS[index % COLORS.length] }));

  let runs = $state([]);
  let active = $state(null);
  let error = $state('');
  let markerText = $state('');
  let markerNote = $state('');
  let run = $state(null);
  let loadingRun = $state(false);
  let selectedIds = $state(['read']);
  let extraIds = $state([]);
  let hoverIndex = $state(null);
  let pinnedIndex = $state(null);

  let amprRunning = $derived(Boolean(status?.ampr?.reachable));
  let allKeys = $derived(
    run ? [...new Set(run.samples.flatMap((sample) => Object.keys(sample.values)))].sort() : [],
  );
  let activeMetrics = $derived.by(() => {
    const base = METRICS.filter((item) => selectedIds.includes(item.id));
    const extra = extraIds.map((key, index) => ({
      id: `raw:${key}`,
      label: key,
      unit: '',
      scale: 1,
      raw: key,
      color: COLORS[(base.length + index) % COLORS.length],
    }));
    return [...base, ...extra];
  });
  let seriesList = $derived(run ? activeMetrics.map((metric) => ({ metric, points: buildSeries(run.samples, metric) })) : []);
  let chart = $derived(buildChart(seriesList, run?.markers ?? [], run?.samples ?? []));
  let activeIndex = $derived(hoverIndex ?? pinnedIndex);
  let activeValues = $derived(activeIndex === null ? [] : valuesAt(activeIndex));

  async function request(path, options) {
    const response = await fetch(path, options);
    if (!response.ok) {
      throw new Error(`${response.status} ${response.statusText}: ${(await response.text()).slice(0, 200)}`);
    }
    return response.json();
  }

  async function loadRuns() {
    try {
      const data = await request('/api/runs');
      runs = data.runs;
      active = data.active;
      error = '';
    } catch (cause) {
      error = String(cause.message ?? cause);
    }
  }

  function parseMetrics(text) {
    const samples = [];
    let current = null;

    for (const line of text.split('\n')) {
      const stamp = /^### (\d+)$/.exec(line);
      if (stamp) {
        current = { t: Number(stamp[1]), values: {} };
        samples.push(current);
        continue;
      }
      if (!current) {
        continue;
      }
      const split = line.indexOf(' ');
      if (split <= 0) {
        continue;
      }
      const key = line.slice(0, split);
      const raw = line.slice(split + 1).trim();
      if (/^-?\d+$/.test(raw)) {
        current.values[key] = Number(raw);
      }
    }
    return samples;
  }

  function intervalValue(sample, previous, id) {
    const delta = (key) => (sample.values[key] ?? 0) - (previous?.values[key] ?? 0);
    if (id === 'read') {
      return delta('apr_reads') > 0 ? delta('apr_read_ns') / delta('apr_reads') : null;
    }
    if (id === 'pack') {
      return delta('pack_jobs') > 0 ? delta('pack_job_ns') / delta('pack_jobs') : null;
    }
    if (id === 'disk') {
      return delta('pread_reads') > 0 ? delta('pread_read_ns') / delta('pread_reads') : null;
    }
    if (id === 'cache') {
      const hits = delta('cache_hits');
      const misses = delta('cache_misses');
      return hits + misses > 0 ? (hits / (hits + misses)) * 100 : null;
    }
    if (id === 'posix_max') {
      return sample.values.posix_read_ns_max ?? null;
    }
    return sample.values.pread_queue_ns_max ?? null;
  }

  function buildSeries(samples, selected) {
    const points = [];
    if (selected.raw) {
      for (let i = 0; i < samples.length; i++) {
        const value = samples[i].values[selected.raw];
        if (typeof value === 'number') {
          points.push({ i, t: samples[i].t, value });
        }
      }
      return points;
    }
    for (let i = 1; i < samples.length; i++) {
      const raw = intervalValue(samples[i], samples[i - 1], selected.id);
      if (raw === null || !Number.isFinite(raw)) {
        continue;
      }
      points.push({ i, t: samples[i].t, value: raw / selected.scale });
    }
    return points;
  }

  function buildChart(series, markers, samples) {
    const width = 640;
    const height = 220;
    const padX = 12;
    const padTop = 10;
    const padBottom = 16;

    if (!samples.length || !series.length) {
      return { width, height, lines: [], dots: [], markers: [], xs: [] };
    }
    const first = samples[0].t;
    const span = samples[samples.length - 1].t - first || 1;
    const xFor = (t) => padX + ((t - first) / span) * (width - padX * 2);
    const lines = [];
    const dots = [];

    for (const { metric, points } of series) {
      const max = Math.max(...points.map((point) => point.value), 0.0001);
      const yFor = (value) => height - padBottom - (value / max) * (height - padTop - padBottom);
      lines.push({
        label: metric.label,
        unit: metric.unit,
        color: metric.color,
        max,
        avg: points.length ? points.reduce((sum, point) => sum + point.value, 0) / points.length : 0,
        points: points.map((point) => `${xFor(point.t).toFixed(1)},${yFor(point.value).toFixed(1)}`).join(' '),
      });
      for (const point of points) {
        dots.push({ x: xFor(point.t), y: yFor(point.value), color: metric.color, sample: point.i });
      }
    }
    return {
      width,
      height,
      lines,
      dots,
      xs: samples.map((sample) => xFor(sample.t)),
      markers: markers
        .filter((marker) => marker.t >= first && marker.t <= first + span)
        .map((marker) => ({ x: xFor(marker.t), text: marker.text })),
    };
  }

  function valuesAt(index) {
    return seriesList.map(({ metric, points }) => {
      const point = points.find((item) => item.i === index);
      return { metric, value: point?.value };
    });
  }

  function pointAt(event) {
    if (!run || !chart.xs.length) {
      return;
    }
    const rect = event.currentTarget.getBoundingClientRect();
    const x = ((event.clientX - rect.left) / rect.width) * chart.width;
    let best = 0;
    let distance = Infinity;
    chart.xs.forEach((position, index) => {
      const next = Math.abs(position - x);
      if (next < distance) {
        distance = next;
        best = index;
      }
    });
    hoverIndex = best;
  }

  function togglePin() {
    if (hoverIndex === null) {
      return;
    }
    pinnedIndex = pinnedIndex === hoverIndex ? null : hoverIndex;
  }

  function toggleMetric(id) {
    if (selectedIds.includes(id)) {
      if (selectedIds.length > 1) {
        selectedIds = selectedIds.filter((item) => item !== id);
      }
    } else {
      selectedIds = [...selectedIds, id];
    }
    hoverIndex = null;
  }

  function toggleExtra(key) {
    extraIds = extraIds.includes(key) ? extraIds.filter((item) => item !== key) : [...extraIds, key];
    hoverIndex = null;
  }

  function parseMarkersJson(text) {
    try {
      const list = JSON.parse(text);
      if (!Array.isArray(list)) {
        return [];
      }
      return list.map((item, index) => ({ t: Number(item.t) || 0, text: String(item.text ?? ''), index }));
    } catch {
      return [];
    }
  }

  async function openRun(runName) {
    loadingRun = true;
    hoverIndex = null;
    pinnedIndex = null;
    try {
      const [metricsResponse, markersResponse] = await Promise.all([
        fetch(`/api/runs/${encodeURIComponent(runName)}/metrics.log`),
        fetch(`/api/runs/${encodeURIComponent(runName)}/markers.json`),
      ]);
      const text = metricsResponse.ok ? await metricsResponse.text() : '';
      const markers = markersResponse.ok ? parseMarkersJson(await markersResponse.text()) : [];
      run = { name: runName, samples: parseMetrics(text), markers };
      error = '';
    } catch (cause) {
      error = String(cause.message ?? cause);
      run = null;
    }
    loadingRun = false;
  }

  async function addMarker() {
    if (!markerText.trim() || !run || name !== active) {
      return;
    }
    try {
      const response = await fetch(`/api/runs/marker?text=${encodeURIComponent(markerText.trim())}`, {
        method: 'POST',
      });
      if (!response.ok) {
        throw new Error(`${response.status} ${response.statusText}: ${(await response.text()).slice(0, 200)}`);
      }
      markerNote = 'Marker saved.';
      markerText = '';
      await openRun(name);
      await loadRuns();
    } catch (cause) {
      markerNote = '';
      error = String(cause.message ?? cause);
    }
  }

  async function deleteMarker(marker) {
    if (!run || !confirm(`Delete marker "${marker.text}"?`)) {
      return;
    }
    try {
      const response = await fetch(
        `/api/runs/${encodeURIComponent(run.name)}/markers?index=${marker.index}`,
        { method: 'DELETE' },
      );
      if (!response.ok) {
        throw new Error(`${response.status} ${response.statusText}: ${(await response.text()).slice(0, 200)}`);
      }
      await openRun(run.name);
      await loadRuns();
    } catch (cause) {
      error = String(cause.message ?? cause);
    }
  }

  async function startRun() {
    markerNote = '';
    try {
      const response = await fetch('/api/runs/start', { method: 'POST' });
      if (!response.ok) {
        throw new Error(`${response.status} ${response.statusText}: ${(await response.text()).slice(0, 200)}`);
      }
      await loadRuns();
      if (active) {
        onOpen(active);
      }
    } catch (cause) {
      error = String(cause.message ?? cause);
    }
  }

  async function stopRun() {
    const stopped = active;
    markerNote = '';
    try {
      const response = await fetch('/api/runs/stop', { method: 'POST' });
      if (!response.ok) {
        throw new Error(`${response.status} ${response.statusText}: ${(await response.text()).slice(0, 200)}`);
      }
      await loadRuns();
      if (stopped && name === stopped) {
        await openRun(stopped);
      }
    } catch (cause) {
      error = String(cause.message ?? cause);
    }
  }

  async function deleteRun(runName) {
    if (!confirm(`Delete run ${runName}?\n\nThis cannot be undone.`)) {
      return;
    }
    try {
      await request(`/api/runs/${encodeURIComponent(runName)}`, { method: 'DELETE' });
      if (name === runName) {
        onBack();
      }
      await loadRuns();
    } catch (cause) {
      error = String(cause.message ?? cause);
    }
  }

  function formatTime(seconds) {
    return seconds ? new Date(seconds * 1000).toLocaleString() : '—';
  }

  function formatClock(seconds) {
    return seconds ? new Date(seconds * 1000).toLocaleTimeString() : '—';
  }

  function formatDuration(entry) {
    const end = entry.end || Math.floor(Date.now() / 1000);
    return `${Math.max(0, end - entry.start)} s`;
  }

  function formatValue(value) {
    if (value >= 100) {
      return value.toFixed(0);
    }
    return value >= 10 ? value.toFixed(1) : value.toFixed(2);
  }

  export function refresh() {
    loadRuns();
    if (name) {
      openRun(name);
    }
  }

  $effect(() => {
    if (name) {
      if (!run || run.name !== name) {
        openRun(name);
      }
    } else {
      run = null;
    }
  });

  onMount(() => {
    loadRuns();
    const timer = setInterval(async () => {
      const current = active;
      if (!current) {
        return;
      }
      await loadRuns();
      if (name && name === current) {
        await openRun(name);
      }
    }, 5000);
    return () => clearInterval(timer);
  });
</script>

<div class="flex flex-col gap-4">
  {#if error}
    <div class="alert alert-error text-sm">
      <span class="min-w-0 break-words">{error}</span>
      <button class="btn btn-ghost btn-xs" onclick={() => (error = '')}>Dismiss</button>
    </div>
  {/if}

  {#if name}
    <div>
      <button class="btn btn-sm" onclick={onBack}>← Back to runs</button>
    </div>

    {#if run}
      <div class="card border border-base-300 bg-base-100 shadow-sm">
        <div class="card-body gap-4">
          <div class="flex flex-wrap items-center gap-2">
            <h3 class="font-mono text-sm font-semibold">{run.name}</h3>
            {#if name === active}<span class="badge badge-success badge-sm">recording</span>{/if}
            <span class="text-xs text-base-content/60">{run.samples.length} samples</span>
            <div class="ml-auto flex flex-wrap gap-2">
              {#if name === active}
                <button class="btn btn-xs btn-error" onclick={stopRun}>Stop run</button>
              {/if}
              <a class="btn btn-xs btn-primary" href={`/api/runs/${encodeURIComponent(run.name)}`} download>Download run</a>
              <button class="btn btn-xs btn-ghost text-error" onclick={() => deleteRun(run.name)}>Delete</button>
            </div>
          </div>

          <div class="flex flex-wrap items-start gap-2">
            <span class="mt-1 w-16 shrink-0 text-[11px] font-semibold uppercase tracking-wide text-base-content/50">Metrics</span>
            <div class="flex flex-wrap gap-1">
              {#each METRICS as item (item.id)}
                <button
                  class="btn btn-xs"
                  class:btn-primary={selectedIds.includes(item.id)}
                  class:btn-ghost={!selectedIds.includes(item.id)}
                  aria-pressed={selectedIds.includes(item.id)}
                  onclick={() => toggleMetric(item.id)}
                >
                  {item.label}
                </button>
              {/each}
              <div class="dropdown dropdown-end">
                <div tabindex="0" role="button" class="btn btn-xs" class:btn-primary={extraIds.length > 0} class:btn-ghost={extraIds.length === 0}>
                  More{extraIds.length ? ` (${extraIds.length})` : ''}
                </div>
                <div
                  tabindex="0"
                  class="dropdown-content z-20 mt-1 max-h-72 w-72 overflow-y-auto rounded-box border border-base-300 bg-base-100 p-2 shadow-lg"
                >
                  {#if allKeys.length}
                    {#each allKeys as key (key)}
                      <label class="flex cursor-pointer items-center gap-2 rounded px-2 py-1 text-xs hover:bg-base-200">
                        <input
                          type="checkbox"
                          class="checkbox checkbox-xs"
                          checked={extraIds.includes(key)}
                          onchange={() => toggleExtra(key)}
                        />
                        <span class="font-mono">{key}</span>
                      </label>
                    {/each}
                  {:else}
                    <span class="text-xs text-base-content/50">No metrics.</span>
                  {/if}
                </div>
              </div>
            </div>
          </div>

          {#if chart.lines.length}
            <div class="relative">
              <svg
                viewBox={`0 0 ${chart.width} ${chart.height}`}
                class="w-full cursor-crosshair rounded-box bg-base-200"
                role="img"
                aria-label="Recorded metrics"
                onmousemove={pointAt}
                onmouseleave={() => (hoverIndex = null)}
                onclick={togglePin}
              >
                {#each chart.markers as marker}
                  <g>
                    <line
                      x1={marker.x}
                      y1="4"
                      x2={marker.x}
                      y2={chart.height - 4}
                      stroke="currentColor"
                      stroke-width="1"
                      stroke-dasharray="3 3"
                      class="text-warning"
                    />
                    <title>{marker.text}</title>
                  </g>
                {/each}
                {#if activeIndex !== null && chart.xs[activeIndex] !== undefined}
                  <line
                    x1={chart.xs[activeIndex]}
                    y1="4"
                    x2={chart.xs[activeIndex]}
                    y2={chart.height - 4}
                    stroke="currentColor"
                    stroke-width="1"
                    class="text-base-content/40"
                  />
                {/if}
                {#each chart.lines as line}
                  <polyline points={line.points} fill="none" stroke={line.color} stroke-width="1.5" />
                {/each}
                {#each chart.dots as dot}
                  <circle cx={dot.x} cy={dot.y} r="2" fill={dot.color} opacity="0.75" />
                {/each}
              </svg>

              {#if activeIndex !== null && run.samples[activeIndex]}
                <div
                  class="pointer-events-none absolute top-1 z-10 min-w-40 rounded-box border border-base-300 bg-base-100 p-2 text-xs shadow-lg"
                  style:left={`${Math.min(78, Math.max(0, (chart.xs[activeIndex] / chart.width) * 100))}%`}
                >
                  <div class="mb-1 font-mono text-[11px] text-base-content/60">{formatClock(run.samples[activeIndex].t)}</div>
                  {#each activeValues as item (item.metric.id)}
                    <div class="flex items-center gap-1.5">
                      <span class="size-2 shrink-0 rounded-full" style:background={item.metric.color}></span>
                      <span class="truncate text-base-content/70">{item.metric.label}</span>
                      <span class="ml-auto font-mono">
                        {item.value === undefined ? '—' : `${formatValue(item.value)} ${item.metric.unit}`}
                      </span>
                    </div>
                  {/each}
                </div>
              {/if}
            </div>

            <div class="flex flex-wrap gap-x-5 gap-y-1 text-xs">
              {#each chart.lines as line}
                <span class="inline-flex items-center gap-1.5">
                  <span class="size-2 rounded-full" style:background={line.color}></span>
                  <span>{line.label}</span>
                  <span class="text-base-content/50">max {formatValue(line.max)} {line.unit} · avg {formatValue(line.avg)} {line.unit}</span>
                </span>
              {/each}
            </div>
          {:else}
            <p class="text-sm text-base-content/60">No numeric samples for the selected metrics.</p>
          {/if}

          <div class="rounded-box border border-base-300 p-3">
            <div class="flex flex-wrap items-center gap-2">
              <h4 class="text-sm font-semibold">Markers</h4>
              <span class="text-xs text-base-content/50">{run.markers.length}</span>
              {#if name === active}
                <div class="ml-auto flex flex-1 gap-2 sm:flex-none">
                  <input
                    class="input input-xs input-bordered min-w-40 flex-1"
                    bind:value={markerText}
                    placeholder="Marker name"
                    onkeydown={(event) => event.key === 'Enter' && addMarker()}
                  />
                  <button class="btn btn-xs" onclick={addMarker} disabled={!markerText.trim()}>Add marker</button>
                </div>
              {:else}
                <span class="ml-auto text-xs text-base-content/50">Open the active run to add markers.</span>
              {/if}
            </div>
            {#if markerNote}<p class="mt-1 text-xs text-base-content/60">{markerNote}</p>{/if}
            <div class="mt-2 flex flex-col gap-1">
              {#each run.markers as marker (marker.index)}
                <div class="flex items-center gap-3 text-xs">
                  <span class="shrink-0 font-mono text-base-content/50">{formatTime(marker.t)}</span>
                  <span class="min-w-0 flex-1 break-words">{marker.text}</span>
                  <button class="btn btn-ghost btn-xs text-error" onclick={() => deleteMarker(marker)}>Delete</button>
                </div>
              {:else}
                <span class="text-xs text-base-content/50">No markers yet.</span>
              {/each}
            </div>
          </div>
        </div>
      </div>
    {:else}
      <div class="flex items-center gap-2 text-sm text-base-content/60">
        {#if loadingRun}<span class="loading loading-spinner loading-xs"></span>{/if}
        Loading run…
      </div>
    {/if}
  {:else}
    <div class="card border border-base-300 bg-base-100 shadow-sm">
      <div class="card-body gap-3">
        <div class="flex flex-wrap items-center gap-2">
          <h3 class="text-sm font-semibold">Recording</h3>
          {#if active}
            <span class="badge badge-success badge-sm">active: {active}</span>
          {:else}
            <span class="badge badge-ghost badge-sm">idle</span>
          {/if}
          <div class="ml-auto flex gap-1">
            {#if active}
              <button class="btn btn-sm" onclick={() => onOpen(active)}>Open run</button>
              <button class="btn btn-sm btn-error" onclick={stopRun}>Stop run</button>
            {:else}
              <button
                class="btn btn-sm btn-primary"
                onclick={startRun}
                disabled={!amprRunning}
                title={amprRunning ? 'Start a run now' : 'The ampr-emu-ng debug build is not answering on port 9090'}
              >
                Start run
              </button>
            {/if}
          </div>
        </div>
        <p class="text-xs text-base-content/60">
          Start a run while the debug build answers on port 9090; it samples /metrics every 2 s, ends after the game
          exits, and can be stopped here or with <span class="font-mono">POST /api/runs/stop</span>.
        </p>
      </div>
    </div>

    <div class="card border border-base-300 bg-base-100 shadow-sm">
      <div class="card-body gap-0 p-0">
        <div class="overflow-x-auto">
          <table class="table">
            <thead>
              <tr>
                <th>Run</th>
                <th>Build</th>
                <th>Started</th>
                <th>Duration</th>
                <th>Samples</th>
                <th></th>
              </tr>
            </thead>
            <tbody>
              {#each runs as entry (entry.name)}
                <tr>
                  <td class="font-mono text-xs">
                    {entry.title || entry.name}
                    <div class="text-[11px] text-base-content/50">{entry.name}</div>
                  </td>
                  <td class="max-w-56 truncate text-xs" title={entry.build}>{entry.build || '—'}</td>
                  <td class="text-xs">{formatTime(entry.start)}</td>
                  <td class="text-xs">{formatDuration(entry)}</td>
                  <td class="text-xs">{entry.samples}</td>
                  <td class="text-right">
                    <div class="flex justify-end gap-1">
                      <button class="btn btn-xs" onclick={() => onOpen(entry.name)} disabled={loadingRun}>Open</button>
                      <a class="btn btn-xs btn-ghost" href={`/api/runs/${encodeURIComponent(entry.name)}`} download>Download</a>
                      <button class="btn btn-xs btn-ghost text-error" onclick={() => deleteRun(entry.name)}>Delete</button>
                    </div>
                  </td>
                </tr>
              {:else}
                <tr><td colspan="6" class="text-sm text-base-content/60">No runs recorded yet.</td></tr>
              {/each}
            </tbody>
          </table>
        </div>
      </div>
    </div>
  {/if}
</div>
