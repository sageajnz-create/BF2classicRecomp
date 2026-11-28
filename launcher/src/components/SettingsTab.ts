import { invoke } from "../tauriBridge.ts";

interface RecompConfig {
  aspect: string;
  res_scale: number;
  window_scale: number;
  fullscreen: number;
  anisotropy: number;
  cas: number;
  gpu_vsh: number;
  shader_cache: number;
  visibility_uav: number;
  pipelined_query: number;
  pb_kick_ack: number;
  vsync: number;
  fps_limit: number;
  show_fps: number;
  mouse_input: number;
  mouse_sens: number;
  mouse_full: number;
  mouse_sens_x: number;
  mouse_sens_y: number;
  mouse_smoothing: number;
  mouse_acc: number;
  mouse_invert_y: number;
  deadzone: number;
  dispatch_gate: number;
  save_dir?: string;
  audio_volume: number;
  audio_mute: number;
  player_name: string;
  session_name: string;
  net_port_base: number;
}

export default {
  async mount(container: HTMLElement) {
    container.innerHTML = `
      <div class="flex-1 flex flex-col max-w-4xl mx-auto w-full pb-6 overflow-auto">
        <div class="flex items-center justify-between mb-6">
          <div>
            <h2 class="text-lg font-bold font-mono text-white">RECOMPILATION SETTINGS</h2>
            <p class="text-xs font-mono text-recomp-textMuted">Bi-directional synchronization with bf2_recomp.ini & environment variables</p>
          </div>
          <div class="flex items-center space-x-3">
            <button id="btn-reset-settings" class="px-4 py-2 rounded-lg bg-recomp-panel hover:bg-recomp-border border border-recomp-border text-xs font-mono font-bold text-slate-300 transition">
              RESET DEFAULTS
            </button>
            <button id="btn-save-settings" class="px-6 py-2 rounded-lg bg-recomp-accent hover:bg-recomp-accentHover text-slate-950 font-bold font-mono tracking-wider transition shadow-[0_0_15px_rgba(56,189,248,0.3)]">
              SAVE CONFIG
            </button>
          </div>
        </div>

        <div class="grid grid-cols-2 gap-6">
          <!-- Graphics Column -->
          <div class="bg-recomp-panel border border-recomp-border rounded-lg p-5 flex flex-col space-y-4">
            <h3 class="text-xs font-mono font-bold text-recomp-accent tracking-widest uppercase border-b border-recomp-border pb-2">
              Graphics & Display Engine
            </h3>

            <div>
              <label class="block text-xs font-mono text-slate-300 mb-1">Internal 3D Render Scale</label>
              <select id="cfg-res-scale" class="w-full bg-recomp-dark border border-recomp-border rounded px-3 py-1.5 text-xs font-mono text-white focus:border-recomp-accent focus:outline-none">
                <option value="1">1x Native (640x480)</option>
                <option value="2">2x High Definition (1280x960 HD)</option>
                <option value="3">3x Quad High Definition (1920x1440 QHD)</option>
                <option value="4">4x Ultra HD 4K (2560x1920 4K)</option>
              </select>
            </div>

            <div>
              <label class="block text-xs font-mono text-slate-300 mb-1">Aspect Ratio</label>
              <select id="cfg-aspect" class="w-full bg-recomp-dark border border-recomp-border rounded px-3 py-1.5 text-xs font-mono text-white focus:border-recomp-accent focus:outline-none">
                <option value="16:9">16:9 (Native Modern Widescreen)</option>
                <option value="16:10">16:10 (Steam Deck / WUXGA)</option>
                <option value="21:9">21:9 (Ultrawide Panoramic)</option>
                <option value="32:9">32:9 (Super-Ultrawide Dual-FHD)</option>
                <option value="4:3">4:3 (Original CRT Aspect)</option>
              </select>
            </div>

            <div class="grid grid-cols-2 gap-3">
              <div>
                <label class="block text-xs font-mono text-slate-300 mb-1">Display Mode</label>
                <select id="cfg-fullscreen" class="w-full bg-recomp-dark border border-recomp-border rounded px-3 py-1.5 text-xs font-mono text-white focus:border-recomp-accent focus:outline-none">
                  <option value="0">Windowed</option>
                  <option value="1">Borderless Fullscreen</option>
                </select>
              </div>
              <div>
                <label class="block text-xs font-mono text-slate-300 mb-1">VSync / Latency</label>
                <select id="cfg-vsync" class="w-full bg-recomp-dark border border-recomp-border rounded px-3 py-1.5 text-xs font-mono text-white focus:border-recomp-accent focus:outline-none">
                  <option value="0">Off (Lowest Latency / VRR)</option>
                  <option value="1">On (Tear-Free Lock)</option>
                </select>
              </div>
            </div>

            <div class="grid grid-cols-2 gap-3">
              <div>
                <label class="block text-xs font-mono text-slate-300 mb-1">AMD CAS Sharpening</label>
                <select id="cfg-cas" class="w-full bg-recomp-dark border border-recomp-border rounded px-3 py-1.5 text-xs font-mono text-white focus:border-recomp-accent focus:outline-none">
                  <option value="1">Enabled (Crisp Textures)</option>
                  <option value="0">Disabled</option>
                </select>
              </div>
              <div>
                <label class="block text-xs font-mono text-slate-300 mb-1">Anisotropic Filtering</label>
                <select id="cfg-anisotropy" class="w-full bg-recomp-dark border border-recomp-border rounded px-3 py-1.5 text-xs font-mono text-white focus:border-recomp-accent focus:outline-none">
                  <option value="16">16x Max Fidelity</option>
                  <option value="8">8x High</option>
                  <option value="4">4x Medium</option>
                  <option value="1">1x Off</option>
                </select>
              </div>
            </div>

            <div>
              <label class="block text-xs font-mono text-slate-300 mb-1">Frame Rate Limit</label>
              <select id="cfg-fps-limit" class="w-full bg-recomp-dark border border-recomp-border rounded px-3 py-1.5 text-xs font-mono text-white focus:border-recomp-accent focus:outline-none">
                <option value="0">Uncapped (Max Smoothness)</option>
                <option value="60">60 FPS</option>
                <option value="120">120 FPS</option>
                <option value="144">144 FPS</option>
                <option value="240">240 FPS</option>
              </select>
            </div>
          </div>

          <!-- Controls Column -->
          <div class="bg-recomp-panel border border-recomp-border rounded-lg p-5 flex flex-col space-y-4">
            <h3 class="text-xs font-mono font-bold text-recomp-accent tracking-widest uppercase border-b border-recomp-border pb-2">
              PC Mouse & Input Calibration
            </h3>

            <div>
              <div class="flex justify-between items-center mb-1">
                <label class="text-xs font-mono text-slate-300">Aim Sensitivity</label>
                <span id="val-sens" class="text-xs font-mono text-recomp-accent font-bold">1.00x</span>
              </div>
              <input id="cfg-sens" type="range" min="0.1" max="5.0" step="0.05" value="1.0" class="w-full accent-recomp-accent bg-recomp-dark h-1.5 rounded cursor-pointer" />
            </div>

            <div class="grid grid-cols-2 gap-3">
              <div>
                <div class="flex justify-between items-center mb-1">
                  <label class="text-xs font-mono text-slate-300">Horizontal Scale (X)</label>
                  <span id="val-sens-x" class="text-xs font-mono text-recomp-accent font-bold">1.00x</span>
                </div>
                <input id="cfg-sens-x" type="range" min="0.1" max="10.0" step="0.01" value="1.0" class="w-full accent-recomp-accent bg-recomp-dark h-1.5 rounded cursor-pointer" />
              </div>
              <div>
                <div class="flex justify-between items-center mb-1">
                  <label class="text-xs font-mono text-slate-300">Vertical Scale (Y)</label>
                  <span id="val-sens-y" class="text-xs font-mono text-recomp-accent font-bold">1.00x</span>
                </div>
                <input id="cfg-sens-y" type="range" min="0.1" max="10.0" step="0.01" value="1.0" class="w-full accent-recomp-accent bg-recomp-dark h-1.5 rounded cursor-pointer" />
              </div>
            </div>

            <div>
              <div class="flex justify-between items-center mb-1">
                <label class="text-xs font-mono text-slate-300">Virtual Stick Deadzone Compensation</label>
                <span id="val-deadzone" class="text-xs font-mono text-recomp-accent font-bold">0.18</span>
              </div>
              <input id="cfg-deadzone" type="range" min="0.0" max="0.5" step="0.01" value="0.18" class="w-full accent-recomp-accent bg-recomp-dark h-1.5 rounded cursor-pointer" />
              <span class="text-[10px] font-mono text-recomp-textMuted mt-1 block">Compensates guest game engine stick threshold for instant micro-aim.</span>
            </div>

            <div>
              <div class="flex justify-between items-center mb-1">
                <label class="text-xs font-mono text-slate-300">Aim Saturation (Full Deflection)</label>
                <span id="val-mouse-full" class="text-xs font-mono text-recomp-accent font-bold">48 px</span>
              </div>
              <input id="cfg-mouse-full" type="range" min="8" max="128" step="1" value="48" class="w-full accent-recomp-accent bg-recomp-dark h-1.5 rounded cursor-pointer" />
            </div>

            <div>
              <div class="flex justify-between items-center mb-1">
                <label class="text-xs font-mono text-slate-300">Aim Acceleration Curve</label>
                <span id="val-acc" class="text-xs font-mono text-recomp-accent font-bold">1.00 (Linear)</span>
              </div>
              <input id="cfg-acc" type="range" min="1.0" max="2.0" step="0.05" value="1.0" class="w-full accent-recomp-accent bg-recomp-dark h-1.5 rounded cursor-pointer" />
            </div>

            <div>
              <label class="block text-xs font-mono text-slate-300 mb-1">EMA Input Smoothing</label>
              <select id="cfg-smoothing" class="w-full bg-recomp-dark border border-recomp-border rounded px-3 py-1.5 text-xs font-mono text-white focus:border-recomp-accent focus:outline-none">
                <option value="0">Off (Raw 1:1)</option>
                <option value="1">On (EMA Filter)</option>
              </select>
            </div>

            <div class="grid grid-cols-2 gap-3 pt-2">
              <div>
                <label class="block text-xs font-mono text-slate-300 mb-1">Vertical Invert</label>
                <select id="cfg-invert-y" class="w-full bg-recomp-dark border border-recomp-border rounded px-3 py-1.5 text-xs font-mono text-white focus:border-recomp-accent focus:outline-none">
                  <option value="0">Normal</option>
                  <option value="1">Inverted</option>
                </select>
              </div>
              <div>
                <label class="block text-xs font-mono text-slate-300 mb-1">Show FPS & LAN HUD</label>
                <select id="cfg-show-fps" class="w-full bg-recomp-dark border border-recomp-border rounded px-3 py-1.5 text-xs font-mono text-white focus:border-recomp-accent focus:outline-none">
                  <option value="1">Enabled</option>
                  <option value="0">Disabled</option>
                </select>
              </div>
            </div>
          </div>

          <!-- Audio Card -->
          <div class="bg-recomp-panel border border-recomp-border rounded-lg p-5 flex flex-col space-y-4">
            <h3 class="text-xs font-mono font-bold text-recomp-accent tracking-widest uppercase border-b border-recomp-border pb-2">
              APU Software Audio
            </h3>
            <div>
              <div class="flex justify-between items-center mb-1">
                <label class="text-xs font-mono text-slate-300">Master Volume</label>
                <span id="val-volume" class="text-xs font-mono text-recomp-accent font-bold">100%</span>
              </div>
              <input id="cfg-volume" type="range" min="0" max="100" step="1" value="100" class="w-full accent-recomp-accent bg-recomp-dark h-1.5 rounded cursor-pointer" />
            </div>
            <div>
              <label class="block text-xs font-mono text-slate-300 mb-1">Mute All Audio (Software)</label>
              <select id="cfg-mute" class="w-full bg-recomp-dark border border-recomp-border rounded px-3 py-1.5 text-xs font-mono text-white focus:border-recomp-accent focus:outline-none">
                <option value="0">Unmuted</option>
                <option value="1">Muted</option>
              </select>
            </div>
          </div>

          <!-- Network Card -->
          <div class="bg-recomp-panel border border-recomp-border rounded-lg p-5 flex flex-col space-y-4">
            <h3 class="text-xs font-mono font-bold text-recomp-accent tracking-widest uppercase border-b border-recomp-border pb-2">
              Multiplayer & LAN Identity
            </h3>
            <div class="grid grid-cols-2 gap-3">
              <div>
                <label class="block text-xs font-mono text-slate-300 mb-1">Player Callsign</label>
                <input id="cfg-player-name" type="text" value="Trooper" class="w-full bg-recomp-dark border border-recomp-border rounded px-3 py-1.5 text-xs font-mono text-white focus:border-recomp-accent focus:outline-none" />
              </div>
              <div>
                <label class="block text-xs font-mono text-slate-300 mb-1">Port Offset (Multi-Client)</label>
                <select id="cfg-net-port-base" class="w-full bg-recomp-dark border border-recomp-border rounded px-3 py-1.5 text-xs font-mono text-white focus:border-recomp-accent focus:outline-none">
                  <option value="0">+0 (Default UDP 1000 / 3658)</option>
                  <option value="1000">+1000 (UDP 2000 / 4658)</option>
                  <option value="2000">+2000 (UDP 3000 / 5658)</option>
                  <option value="3000">+3000 (UDP 4000 / 6658)</option>
                </select>
              </div>
            </div>
            <div>
              <label class="block text-xs font-mono text-slate-300 mb-1">Default Host Session Title</label>
              <input id="cfg-session-name" type="text" value="SWBF2 Recomp Match" class="w-full bg-recomp-dark border border-recomp-border rounded px-3 py-1.5 text-xs font-mono text-white focus:border-recomp-accent focus:outline-none" />
            </div>
          </div>
        </div>
      </div>
    `;

    const makeDefaultConfig = (): RecompConfig => ({
      aspect: "16:9",
      res_scale: 2,
      window_scale: 2,
      fullscreen: 0,
      anisotropy: 16,
      cas: 1,
      gpu_vsh: 1,
      shader_cache: 1,
      visibility_uav: 1,
      pipelined_query: 0,
      pb_kick_ack: 0,
      vsync: 0,
      fps_limit: 0,
      show_fps: 1,
      mouse_input: 1,
      mouse_sens: 1.0,
      mouse_full: 48,
      mouse_sens_x: 1.0,
      mouse_sens_y: 1.0,
      mouse_smoothing: 0,
      mouse_acc: 1.0,
      mouse_invert_y: 0,
      deadzone: 0.18,
      dispatch_gate: 1,
      audio_volume: 100,
      audio_mute: 0,
      player_name: "Trooper",
      session_name: "SWBF2 Recomp Match",
      net_port_base: 0,
    });

    let activeConfig: RecompConfig = makeDefaultConfig();

    const applyToForm = (cfg: RecompConfig) => {
      (container.querySelector<HTMLElement>("#cfg-res-scale") as HTMLSelectElement).value = String(cfg.res_scale);
      (container.querySelector<HTMLElement>("#cfg-aspect") as HTMLSelectElement).value = cfg.aspect;
      (container.querySelector<HTMLElement>("#cfg-fullscreen") as HTMLSelectElement).value = String(cfg.fullscreen);
      (container.querySelector<HTMLElement>("#cfg-vsync") as HTMLSelectElement).value = String(cfg.vsync);
      (container.querySelector<HTMLElement>("#cfg-cas") as HTMLSelectElement).value = String(cfg.cas);
      (container.querySelector<HTMLElement>("#cfg-anisotropy") as HTMLSelectElement).value = String(cfg.anisotropy);
      (container.querySelector<HTMLElement>("#cfg-fps-limit") as HTMLSelectElement).value = String(cfg.fps_limit);

      (container.querySelector<HTMLElement>("#cfg-sens") as HTMLInputElement).value = String(cfg.mouse_sens);
      (container.querySelector<HTMLElement>("#val-sens") as HTMLElement).innerText = `${cfg.mouse_sens.toFixed(2)}x`;

      (container.querySelector<HTMLElement>("#cfg-sens-x") as HTMLInputElement).value = String(cfg.mouse_sens_x ?? 1.0);
      (container.querySelector<HTMLElement>("#val-sens-x") as HTMLElement).innerText = `${(cfg.mouse_sens_x ?? 1.0).toFixed(2)}x`;

      (container.querySelector<HTMLElement>("#cfg-sens-y") as HTMLInputElement).value = String(cfg.mouse_sens_y ?? 1.0);
      (container.querySelector<HTMLElement>("#val-sens-y") as HTMLElement).innerText = `${(cfg.mouse_sens_y ?? 1.0).toFixed(2)}x`;

      (container.querySelector<HTMLElement>("#cfg-deadzone") as HTMLInputElement).value = String(cfg.deadzone);
      (container.querySelector<HTMLElement>("#val-deadzone") as HTMLElement).innerText = cfg.deadzone.toFixed(2);

      (container.querySelector<HTMLElement>("#cfg-mouse-full") as HTMLInputElement).value = String(cfg.mouse_full ?? 48);
      (container.querySelector<HTMLElement>("#val-mouse-full") as HTMLElement).innerText = `${cfg.mouse_full ?? 48} px`;

      (container.querySelector<HTMLElement>("#cfg-acc") as HTMLInputElement).value = String(cfg.mouse_acc);
      (container.querySelector<HTMLElement>("#val-acc") as HTMLElement).innerText = cfg.mouse_acc === 1.0 ? "1.00 (Linear)" : `${cfg.mouse_acc.toFixed(2)} (Curved)`;

      (container.querySelector<HTMLElement>("#cfg-smoothing") as HTMLSelectElement).value = String(cfg.mouse_smoothing ?? 0);
      (container.querySelector<HTMLElement>("#cfg-invert-y") as HTMLSelectElement).value = String(cfg.mouse_invert_y);
      (container.querySelector<HTMLElement>("#cfg-show-fps") as HTMLSelectElement).value = String(cfg.show_fps);

      (container.querySelector<HTMLElement>("#cfg-volume") as HTMLInputElement).value = String(cfg.audio_volume ?? 100);
      (container.querySelector<HTMLElement>("#val-volume") as HTMLElement).innerText = `${cfg.audio_volume ?? 100}%`;
      (container.querySelector<HTMLElement>("#cfg-mute") as HTMLSelectElement).value = String(cfg.audio_mute ?? 0);

      (container.querySelector<HTMLElement>("#cfg-player-name") as HTMLInputElement).value = cfg.player_name || "Trooper";
      (container.querySelector<HTMLElement>("#cfg-session-name") as HTMLInputElement).value = cfg.session_name || "SWBF2 Recomp Match";
      (container.querySelector<HTMLElement>("#cfg-net-port-base") as HTMLSelectElement).value = String(cfg.net_port_base ?? 0);
    };

    try {
      activeConfig = await invoke<RecompConfig>("get_game_config");
      applyToForm(activeConfig);
    } catch (e) {
      console.warn("Failed to load initial settings:", e);
    }

    const volInput = container.querySelector<HTMLElement>("#cfg-volume") as HTMLInputElement;
    volInput?.addEventListener("input", () => {
      const el = container.querySelector<HTMLElement>("#val-volume");
      if (el) el.innerText = `${volInput.value}%`;
    });

    container.querySelector<HTMLElement>("#btn-reset-settings")?.addEventListener("click", () => {
      activeConfig = makeDefaultConfig();
      applyToForm(activeConfig);
    });

    // Interactive slider value updates
    const bindSlider = (id: string, valId: string, fmt: (v: number) => string): HTMLInputElement => {
      const input = container.querySelector<HTMLElement>(id) as HTMLInputElement;
      input?.addEventListener("input", () => {
        const valElem = container.querySelector<HTMLElement>(valId);
        if (valElem) valElem.innerText = fmt(parseFloat(input.value));
      });
      return input;
    };
    const sensInput = bindSlider("#cfg-sens", "#val-sens", (v) => `${v.toFixed(2)}x`);
    const sensXInput = bindSlider("#cfg-sens-x", "#val-sens-x", (v) => `${v.toFixed(2)}x`);
    const sensYInput = bindSlider("#cfg-sens-y", "#val-sens-y", (v) => `${v.toFixed(2)}x`);
    const dzInput = bindSlider("#cfg-deadzone", "#val-deadzone", (v) => v.toFixed(2));
    const mouseFullInput = bindSlider("#cfg-mouse-full", "#val-mouse-full", (v) => `${Math.round(v)} px`);
    const accInput = bindSlider("#cfg-acc", "#val-acc", (v) => v === 1.0 ? "1.00 (Linear)" : `${v.toFixed(2)} (Curved)`);

    // Save button
    container.querySelector<HTMLElement>("#btn-save-settings")?.addEventListener("click", async () => {
      const updated: RecompConfig = {
        ...activeConfig,
        res_scale: parseInt((container.querySelector<HTMLElement>("#cfg-res-scale") as HTMLSelectElement).value, 10),
        aspect: (container.querySelector<HTMLElement>("#cfg-aspect") as HTMLSelectElement).value,
        fullscreen: parseInt((container.querySelector<HTMLElement>("#cfg-fullscreen") as HTMLSelectElement).value, 10),
        vsync: parseInt((container.querySelector<HTMLElement>("#cfg-vsync") as HTMLSelectElement).value, 10),
        cas: parseInt((container.querySelector<HTMLElement>("#cfg-cas") as HTMLSelectElement).value, 10),
        anisotropy: parseInt((container.querySelector<HTMLElement>("#cfg-anisotropy") as HTMLSelectElement).value, 10),
        fps_limit: parseInt((container.querySelector<HTMLElement>("#cfg-fps-limit") as HTMLSelectElement).value, 10),
        mouse_sens: parseFloat(sensInput.value),
        mouse_sens_x: parseFloat(sensXInput.value),
        mouse_sens_y: parseFloat(sensYInput.value),
        deadzone: parseFloat(dzInput.value),
        mouse_full: parseInt(mouseFullInput.value, 10),
        mouse_acc: parseFloat(accInput.value),
        mouse_smoothing: parseInt((container.querySelector<HTMLElement>("#cfg-smoothing") as HTMLSelectElement).value, 10),
        mouse_invert_y: parseInt((container.querySelector<HTMLElement>("#cfg-invert-y") as HTMLSelectElement).value, 10),
        show_fps: parseInt((container.querySelector<HTMLElement>("#cfg-show-fps") as HTMLSelectElement).value, 10),
        audio_volume: parseInt(volInput.value, 10),
        audio_mute: parseInt((container.querySelector<HTMLElement>("#cfg-mute") as HTMLSelectElement).value, 10),
        player_name: (container.querySelector<HTMLElement>("#cfg-player-name") as HTMLInputElement).value.trim() || "Trooper",
        session_name: (container.querySelector<HTMLElement>("#cfg-session-name") as HTMLInputElement).value.trim() || "SWBF2 Recomp Match",
        net_port_base: parseInt((container.querySelector<HTMLElement>("#cfg-net-port-base") as HTMLSelectElement).value, 10),
      };

      try {
        await invoke("save_game_config", { config: updated });
        activeConfig = updated;
        const resLabels: Record<number, string> = {
          1: "640x480 (1x Native)",
          2: "1280x960 (2x HD)",
          3: "1920x1440 (3x QHD)",
          4: "2560x1920 (4x 4K)",
        };
        const footerRes = container.isConnected ? document.getElementById("footer-res-summary") : null;
        if (footerRes) footerRes.innerText = `INTERNAL: ${resLabels[updated.res_scale] || "2x HD"} | ASPECT: ${updated.aspect}`;

        const saveBtn = container.querySelector<HTMLElement>("#btn-save-settings");
        if (saveBtn) {
          const original = saveBtn.innerText;
          saveBtn.innerText = "SAVED!";
          saveBtn.className = "px-6 py-2 rounded-lg bg-emerald-500 text-slate-950 font-bold font-mono tracking-wider transition";
          setTimeout(() => {
            saveBtn.innerText = original;
            saveBtn.className = "px-6 py-2 rounded-lg bg-recomp-accent hover:bg-recomp-accentHover text-slate-950 font-bold font-mono tracking-wider transition shadow-[0_0_15px_rgba(56,189,248,0.3)]";
          }, 1500);
        }
      } catch (err: any) {
        const saveBtn = container.querySelector<HTMLElement>("#btn-save-settings");
        if (saveBtn) {
          const original = saveBtn.innerText;
          saveBtn.innerText = "SAVE FAILED";
          saveBtn.className = "px-6 py-2 rounded-lg bg-recomp-imperial text-white font-bold font-mono tracking-wider transition";
          setTimeout(() => {
            saveBtn.innerText = original;
            saveBtn.className = "px-6 py-2 rounded-lg bg-recomp-accent hover:bg-recomp-accentHover text-slate-950 font-bold font-mono tracking-wider transition shadow-[0_0_15px_rgba(56,189,248,0.3)]";
          }, 2000);
        }
        console.error("Failed to save settings:", err);
      }
    });
  },
};
