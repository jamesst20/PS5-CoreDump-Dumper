<!-- SPDX-License-Identifier: MIT -->
<script>
  let { status = null, busy = false, onRefresh } = $props();

  let game = $derived(status?.game ?? null);
  let titleName = $derived(status?.title_name ?? '');
  let ampr = $derived(Boolean(status?.ampr?.reachable));
  let build = $derived(status?.ampr?.build ?? '');
</script>

<div class="card border border-base-300 bg-base-100 shadow-sm">
  <div class="card-body gap-3">
    <div class="flex flex-wrap items-start justify-between gap-3">
      <div class="flex min-w-0 items-start gap-3">
        <div class="flex size-10 shrink-0 items-center justify-center rounded-box bg-primary/10 text-primary">
          <svg class="size-5" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" aria-hidden="true">
            <path d="M3 12h4l2-7 4 14 2-7h6" />
          </svg>
        </div>
        <div class="min-w-0">
          <h2 class="text-lg font-semibold leading-tight">Ampr-emu-ng</h2>
          <div class="mt-1 flex flex-wrap items-center gap-2">
            <span class="badge badge-sm gap-1.5 {ampr ? 'badge-success' : 'badge-ghost'}">
              <span class="size-1.5 rounded-full {ampr ? 'bg-current' : 'bg-base-content/40'}"></span>
              {ampr ? 'Online' : game ? 'Game running, debug build not loaded' : 'No game running'}
            </span>
            {#if ampr}<span class="text-xs text-base-content/50">debug API :9090</span>{/if}
          </div>
        </div>
      </div>
      <button class="btn btn-ghost btn-sm gap-1.5" onclick={onRefresh} disabled={busy}>
        {#if busy}
          <span class="loading loading-spinner loading-xs"></span>
        {:else}
          <svg class="size-4" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" aria-hidden="true">
            <path d="M20 11a8 8 0 1 0-2.3 5.7" />
            <path d="M20 4v7h-7" />
          </svg>
        {/if}
        Refresh
      </button>
    </div>

    <div class="grid gap-3 sm:grid-cols-2">
      <div class="rounded-box bg-base-200/60 px-3 py-2">
        <div class="text-[11px] font-medium uppercase tracking-wide text-base-content/50">Running title</div>
        <div class="mt-0.5 break-words text-sm text-base-content/80">{titleName || game || 'none'}</div>
        {#if titleName && game}
          <div class="font-mono text-[11px] text-base-content/50">{game}</div>
        {/if}
      </div>
      <div class="rounded-box bg-base-200/60 px-3 py-2">
        <div class="text-[11px] font-medium uppercase tracking-wide text-base-content/50">Build</div>
        <div class="mt-0.5 break-all font-mono text-xs text-base-content/80">{ampr && build ? build : '—'}</div>
      </div>
    </div>

    {#if !ampr}
      <p class="text-xs text-base-content/60">
        {#if game}
          The debug build is not answering on port 9090. Install
          <span class="font-mono">libSceAmpr-debug.sprx</span> to use the debug pages and run recording.
        {:else}
          Launch a game with the ampr-emu-ng debug build to use the debug pages and run recording. Saved traces and past
          runs are still available.
        {/if}
      </p>
    {/if}
  </div>
</div>
