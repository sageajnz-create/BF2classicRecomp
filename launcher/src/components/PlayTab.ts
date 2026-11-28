import { invoke, listen, type LaunchResult } from "../tauriBridge.ts";

interface RecompConfig {
  aspect: string;
  res_scale: number;
  fullscreen: number;
  mouse_input: number;
  audio_volume: number;
  audio_mute: number;
  player_name: string;
}

interface ModInfo {
  id: string;
  title: string;
  is_enabled: boolean;
}

interface RuntimeDiagnostics {
  binary_path: string;
  binary_exists: boolean;
  ini_path: string;
  game_dir: string;
  game_files_ready: boolean;
  running_instances: number;
  kernel_log_tail: string;
  stderr_log_tail: string;
}

let unlistenExit: (() => void) | null = null;

export default {
  unmount() {
    if (unlistenExit) {
      unlistenExit();
      unlistenExit = null;
    }
  },
  async mount(container: HTMLElement) {
    container.innerHTML = `
      <div class="flex-1 flex flex-col justify-between max-w-4xl mx-auto w-full py-4">
        <!-- Hero Banner -->
        <div class="relative overflow-hidden rounded-xl border border-recomp-border bg-gradient-to-r from-recomp-panel to-slate-900 p-8 shadow-2xl">
          <div class="absolute -right-10 -bottom-10 w-64 h-64 opacity-10 pointer-events-none">
            <svg viewBox="0 0 100 100" fill="currentColor" class="text-recomp-accent">
              <polygon points="50,5 95,25 95,75 50,95 5,75 5,25" />
            </svg>
          </div>
          <div class="relative z-10">
            <span class="inline-block px-2.5 py-0.5 rounded text-[11px] font-mono tracking-widest font-semibold bg-recomp-accent/20 text-recomp-accent border border-recomp-accent/30 mb-3 uppercase">
              Static Recompilation Engine v1.0
            </span>
            <h2 class="text-3xl font-extrabold tracking-tight text-white mb-2">STAR WARS: BATTLEFRONT II</h2>
            <p class="text-recomp-textMuted text-sm max-w-lg mb-6">
              Original Xbox binary lifted into modern native 64-bit Direct3D 11 (Windows) / OpenGL 4.3 (Linux) runtime. Unlocked 60+ FPS, 1:1 raw PC mouse aim, and high-definition upscaling.
            </p>

            <div class="flex items-center space-x-4">
              <button id="btn-launch-game" class="px-8 py-3.5 rounded-lg bg-recomp-accent hover:bg-recomp-accentHover text-slate-950 font-bold font-mono tracking-wider transition-all duration-200 transform hover:scale-[1.02] shadow-[0_0_20px_rgba(56,189,248,0.4)] flex items-center space-x-2">
                <svg class="w-5 h-5 fill-current" viewBox="0 0 24 24"><path d="M8 5v14l11-7z"/></svg>
                <span>LAUNCH GAME</span>
              </button>
              <button id="btn-launch-windowed" class="px-4 py-3.5 rounded-lg bg-recomp-dark/80 hover:bg-recomp-border/70 border border-recomp-border text-xs font-mono font-bold text-slate-200 transition">
                WINDOWED
              </button>
              <div id="play-status-pill" class="flex items-center space-x-2 text-xs font-mono text-emerald-400">
                <span class="w-2.5 h-2.5 rounded-full bg-emerald-400 animate-pulse"></span>
                <span>STATUS: READY</span>
              </div>
            </div>
          </div>
        </div>

        <!-- Telemetry Cards -->
        <div class="grid grid-cols-3 gap-4 my-5">
          <div class="bg-recomp-panel border border-recomp-border rounded-lg p-4">
            <span class="text-xs font-mono text-recomp-textMuted uppercase tracking-wider">Display Target</span>
            <div id="card-resolution" class="text-lg font-bold font-mono text-white mt-1">1280x960 (2x HD)</div>
            <span id="card-aspect" class="text-[11px] font-mono text-recomp-accent">Aspect: 16:9 Widescreen</span>
          </div>
          <div class="bg-recomp-panel border border-recomp-border rounded-lg p-4">
            <span class="text-xs font-mono text-recomp-textMuted uppercase tracking-wider">Audio & Controls</span>
            <div id="card-controls" class="text-lg font-bold font-mono text-white mt-1">1:1 Raw Mouse Aim</div>
            <span id="card-audio-profile" class="text-[11px] font-mono text-emerald-400">Volume: 100% | Trooper</span>
          </div>
          <div class="bg-recomp-panel border border-recomp-border rounded-lg p-4">
            <span class="text-xs font-mono text-recomp-textMuted uppercase tracking-wider">Active Addons</span>
            <div id="card-mods" class="text-lg font-bold font-mono text-white mt-1">Loading...</div>
            <span class="text-[11px] font-mono text-recomp-textMuted">T:\$C DLC & Mod Staging</span>
          </div>
        </div>

        <!-- Runtime Diagnostics & Live Logs -->
        <div class="bg-recomp-panel border border-recomp-border rounded-lg p-4 mb-4">
          <div class="flex items-center justify-between">
            <div class="flex items-center space-x-3 text-xs font-mono">
              <span class="text-recomp-accent font-bold uppercase tracking-wider">Runtime Diagnostics</span>
              <span id="diag-summary" class="text-recomp-textMuted">Inspecting workspace...</span>
            </div>
            <div class="flex items-center space-x-2">
              <button id="btn-refresh-diag" class="px-2.5 py-1 rounded bg-recomp-dark border border-recomp-border hover:border-recomp-accent text-[10px] font-mono text-slate-300">REFRESH LOGS</button>
              <button id="btn-toggle-diag" class="px-2.5 py-1 rounded bg-recomp-dark border border-recomp-border hover:border-recomp-accent text-[10px] font-mono text-recomp-accent">SHOW LOGS</button>
            </div>
          </div>
          <div id="diag-drawer" class="hidden mt-3 grid grid-cols-2 gap-3 text-[10px] font-mono">
            <div>
              <div class="text-recomp-textMuted mb-1">STDERR / ENGINE TRACE</div>
              <pre id="diag-stderr" class="bg-black/50 border border-recomp-border/60 rounded p-2 text-slate-300 max-h-28 overflow-auto whitespace-pre-wrap"></pre>
            </div>
            <div>
              <div class="text-recomp-textMuted mb-1">XBOX KERNEL LOG</div>
              <pre id="diag-kernel" class="bg-black/50 border border-recomp-border/60 rounded p-2 text-slate-300 max-h-28 overflow-auto whitespace-pre-wrap"></pre>
            </div>
          </div>
        </div>

        <!-- Crash Alert Modal (Hidden by default) -->
        <div id="crash-alert" class="hidden bg-red-950/40 border border-red-500/40 rounded-lg p-4 text-xs font-mono text-red-200">
          <div class="flex items-center space-x-2 font-bold mb-1">
            <span class="text-red-400">XBOX RECOMP CRASH REPORT:</span>
          </div>
          <pre id="crash-log-text" class="overflow-x-auto text-[11px] text-red-300 max-h-32 bg-black/40 p-2 rounded mt-2"></pre>
        </div>
      </div>
    `;

    // Fetch config and mods
    try {
      const cfg = await invoke<RecompConfig>("get_game_config");
      const resLabels: Record<number, string> = {
        1: "640x480 (1x Native)",
        2: "1280x960 (2x HD)",
        3: "1920x1440 (3x QHD)",
        4: "2560x1920 (4x 4K)",
      };
      const resElem = container.querySelector<HTMLElement>("#card-resolution");
      if (resElem) resElem.innerText = resLabels[cfg.res_scale] || "1280x960 (2x HD)";

      const aspectElem = container.querySelector<HTMLElement>("#card-aspect");
      if (aspectElem) aspectElem.innerText = `Aspect: ${cfg.aspect} (${cfg.fullscreen ? "Fullscreen" : "Windowed"})`;

      const footerRes = container.isConnected ? document.getElementById("footer-res-summary") : null;
      if (footerRes) footerRes.innerText = `INTERNAL: ${resLabels[cfg.res_scale] || "2x HD"} | ASPECT: ${cfg.aspect}`;

      const audioElem = container.querySelector<HTMLElement>("#card-audio-profile");
      if (audioElem) {
        const audioTxt = cfg.audio_mute ? "MUTED" : `${cfg.audio_volume ?? 100}% Vol`;
        audioElem.innerText = `Audio: ${audioTxt} | Callsign: ${cfg.player_name || "Trooper"}`;
      }
    } catch (e) {
      console.warn("Failed to load config for play tab:", e);
    }

    async function refreshDiagnostics() {
      try {
        const diag = await invoke<RuntimeDiagnostics>("get_runtime_diagnostics");
        const sum = container.querySelector<HTMLElement>("#diag-summary");
        if (sum) {
          sum.innerText = `Binary: ${diag.binary_exists ? "READY" : "MISSING"} | Disc Assets: ${diag.game_files_ready ? "READY" : "MISSING"} | Active: ${diag.running_instances}`;
          sum.className = diag.binary_exists && diag.game_files_ready ? "text-emerald-400" : "text-amber-400";
        }
        const stderrEl = container.querySelector<HTMLElement>("#diag-stderr");
        if (stderrEl) stderrEl.innerText = diag.stderr_log_tail || "(no stderr.txt yet)";
        const kernEl = container.querySelector<HTMLElement>("#diag-kernel");
        if (kernEl) kernEl.innerText = diag.kernel_log_tail || "(no xbox_kernel.log yet)";
      } catch {
        // ignore in web-only static host
      }
    }
    void refreshDiagnostics();

    container.querySelector<HTMLElement>("#btn-refresh-diag")?.addEventListener("click", refreshDiagnostics);
    container.querySelector<HTMLElement>("#btn-toggle-diag")?.addEventListener("click", (e) => {
      const drawer = container.querySelector<HTMLElement>("#diag-drawer");
      const btn = e.currentTarget as HTMLElement;
      if (drawer) {
        const hidden = drawer.classList.toggle("hidden");
        btn.innerText = hidden ? "SHOW LOGS" : "HIDE LOGS";
      }
    });

    try {
      const mods = await invoke<ModInfo[]>("list_mods");
      const activeCount = mods.filter((m) => m.is_enabled).length;
      const modsElem = container.querySelector<HTMLElement>("#card-mods");
      if (modsElem) modsElem.innerText = `${activeCount} Enabled / ${mods.length} Total`;
    } catch {
      const modsElem = container.querySelector<HTMLElement>("#card-mods");
      if (modsElem) modsElem.innerText = "0 Installed";
    }

    async function triggerLaunch(fullscreenOverride?: boolean) {
      const statusPill = container.querySelector<HTMLElement>("#play-status-pill");
      const crashAlert = container.querySelector<HTMLElement>("#crash-alert");
      if (crashAlert) crashAlert.className = "hidden";

      try {
        if (statusPill) {
          statusPill.innerHTML = `
            <span class="w-2.5 h-2.5 rounded-full bg-recomp-accent animate-ping"></span>
            <span class="text-recomp-accent">STATUS: RUNNING</span>
          `;
        }
        const options = typeof fullscreenOverride === "boolean" ? { fullscreen_override: fullscreenOverride } : {};
        const res = await invoke<LaunchResult>("launch_game", { options });
        if (res?.mode === "web-preview") {
          const crashAlert = container.querySelector<HTMLElement>("#crash-alert");
          const crashLogText = container.querySelector<HTMLElement>("#crash-log-text");
          if (crashAlert && crashLogText) {
            crashAlert.className = "bg-recomp-panel border border-recomp-accent/40 rounded-lg p-4 text-xs font-mono text-recomp-textLight";
            const headerSpan = crashAlert.querySelector("span");
            if (headerSpan) {
              headerSpan.className = "text-recomp-accent";
              headerSpan.innerText = "LAUNCH COMMAND PREVIEW (WEB CONTAINER):";
            }
            const envSummary = Object.entries(res.envs || {})
              .slice(0, 8)
              .map(([k, v]) => `${k}=${v}`)
              .join(" ");
            crashLogText.className = "overflow-x-auto text-[11px] text-slate-300 max-h-32 bg-black/40 p-2 rounded mt-2";
            crashLogText.innerText = `${res.message}\n\nTarget: ${res.binary} ${(res.args || []).join(" ")}\nEnv: ${envSummary} ...`;
          }
        }
      } catch (err: any) {
        if (statusPill) {
          statusPill.innerHTML = `
            <span class="w-2.5 h-2.5 rounded-full bg-recomp-imperial"></span>
            <span class="text-recomp-imperial">ERROR</span>
          `;
        }
        const crashAlert = container.querySelector<HTMLElement>("#crash-alert");
        const crashLogText = container.querySelector<HTMLElement>("#crash-log-text");
        if (crashAlert && crashLogText) {
          crashAlert.className = "bg-red-950/40 border border-red-500/40 rounded-lg p-4 text-xs font-mono text-red-200";
          crashLogText.innerText = "Launch Failed: " + (err?.message || err?.toString() || "Unknown error");
        }
      }
    }

    container.querySelector<HTMLElement>("#btn-launch-game")?.addEventListener("click", () => triggerLaunch());
    container.querySelector<HTMLElement>("#btn-launch-windowed")?.addEventListener("click", () => triggerLaunch(false));

    // Listen for game exit event
    if (!container.isConnected) return;
    const unsubscribe = await listen<any>("game-exit", (event) => {
      const statusPill = container.querySelector<HTMLElement>("#play-status-pill");
      if (statusPill) {
        statusPill.innerHTML = `
          <span class="w-2.5 h-2.5 rounded-full bg-emerald-400"></span>
          <span class="text-emerald-400">STATUS: READY</span>
        `;
      }

      if (event.payload?.exit_code !== 0 && event.payload?.crash_log) {
        const crashAlert = container.querySelector<HTMLElement>("#crash-alert");
        const crashLogText = container.querySelector<HTMLElement>("#crash-log-text");
        if (crashAlert && crashLogText) {
          crashAlert.className = "bg-red-950/40 border border-red-500/40 rounded-lg p-4 text-xs font-mono text-red-200";
          crashLogText.innerText = event.payload.crash_log;
        }
      }
    });
    if (container.isConnected) unlistenExit = unsubscribe;
    else unsubscribe();
  },
};
