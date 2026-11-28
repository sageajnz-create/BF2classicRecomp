import { escapeHtml } from "../escapeHtml.ts";
import { invoke, type LaunchResult } from "../tauriBridge.ts";

interface ServerInfo {
  id: string;
  name: string;
  ip: string;
  port: number;
  map: string;
  mode: string;
  players: number;
  max_players: number;
  ping_ms: number;
  requires_password: boolean;
  is_lan: boolean;
}

interface ServerDirectoryResult {
  servers: ServerInfo[];
  master_online: boolean;
  status_message?: string | null;
}

const BOOKMARKS_KEY = "swbf2_recomp_direct_bookmarks";

function loadBookmarks(): Array<{ label: string; endpoint: string }> {
  try {
    const raw = localStorage.getItem(BOOKMARKS_KEY);
    if (raw) {
      const parsed = JSON.parse(raw);
      if (Array.isArray(parsed)) return parsed;
    }
  } catch {
    // ignore storage failures
  }
  return [{ label: "Localhost Host", endpoint: "127.0.0.1:1000" }];
}

function saveBookmarks(list: Array<{ label: string; endpoint: string }>): void {
  try {
    localStorage.setItem(BOOKMARKS_KEY, JSON.stringify(list));
  } catch {
    // ignore
  }
}

export default {
  async mount(container: HTMLElement) {
    container.innerHTML = `
      <div class="flex-1 flex flex-col max-w-5xl mx-auto w-full">
        <!-- Control Header -->
        <div class="flex flex-wrap items-center justify-between gap-2 mb-3">
          <div class="flex items-center space-x-2">
            <button id="src-lan" class="px-3.5 py-1.5 rounded text-xs font-mono font-bold bg-recomp-accent text-slate-950">
              LAN SYSTEM LINK (3658 / 1001)
            </button>
            <button id="src-internet" class="px-3.5 py-1.5 rounded text-xs font-mono font-bold bg-recomp-panel hover:bg-recomp-border/60 text-recomp-textMuted hover:text-white border border-recomp-border">
              ONLINE DIRECTORY
            </button>
          </div>

          <div class="flex items-center space-x-2">
            <div class="flex items-center space-x-1.5 bg-recomp-panel border border-recomp-border rounded px-3 py-1">
              <span class="text-[11px] font-mono text-recomp-textMuted">DIRECT IP:</span>
              <input id="direct-ip" type="text" value="127.0.0.1:1000" placeholder="127.0.0.1:1000" class="bg-transparent text-xs font-mono text-white placeholder-slate-600 focus:outline-none w-36" />
              <button id="btn-save-bookmark" title="Save endpoint" class="px-1.5 py-0.5 rounded bg-recomp-dark hover:bg-recomp-border text-slate-300 text-[10px] font-mono">+PIN</button>
              <button id="btn-direct-connect" class="px-2 py-0.5 rounded bg-recomp-accent/20 hover:bg-recomp-accent/40 text-recomp-accent text-[10px] font-mono font-semibold">
                JOIN
              </button>
            </div>
            <button id="btn-refresh-servers" class="px-3 py-1.5 rounded bg-recomp-panel border border-recomp-border hover:bg-recomp-border text-xs font-mono text-recomp-textLight flex items-center space-x-1.5">
              <svg class="w-3.5 h-3.5" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M21 2v6h-6M3 12a9 9 0 0 1 15-6.7L21 8M3 22v-6h6M21 12a9 9 0 0 1-15 6.7L3 16"/></svg>
              <span>REFRESH</span>
            </button>
          </div>
        </div>

        <!-- Host / Multi-Instance Quick Strip -->
        <div class="bg-recomp-panel border border-recomp-border rounded-lg p-3 mb-3 grid grid-cols-12 gap-2 items-center font-mono text-xs">
          <div class="col-span-3">
            <span class="block text-[10px] text-recomp-textMuted mb-0.5">CALLSIGN</span>
            <input id="mp-player-name" type="text" value="Trooper" class="w-full bg-recomp-dark border border-recomp-border rounded px-2 py-1 text-white focus:outline-none focus:border-recomp-accent" />
          </div>
          <div class="col-span-4">
            <span class="block text-[10px] text-recomp-textMuted mb-0.5">HOST SESSION NAME</span>
            <input id="mp-session-name" type="text" value="SWBF2 Recomp Match" class="w-full bg-recomp-dark border border-recomp-border rounded px-2 py-1 text-white focus:outline-none focus:border-recomp-accent" />
          </div>
          <div class="col-span-5 flex items-end justify-end space-x-2 pt-3">
            <button id="btn-host-match" class="px-3 py-1.5 rounded bg-emerald-500/20 hover:bg-emerald-500/30 border border-emerald-500/40 text-emerald-300 font-bold text-[11px]">
              HOST LAN (+0 / UDP 1000)
            </button>
            <button id="btn-launch-client2" class="px-3 py-1.5 rounded bg-recomp-accent hover:bg-recomp-accentHover text-slate-950 font-bold text-[11px]">
              LAUNCH 2ND CLIENT (+2000)
            </button>
          </div>
        </div>

        <!-- Pinned Endpoints -->
        <div id="bookmarks-bar" class="flex flex-wrap items-center gap-2 mb-3 text-[11px] font-mono"></div>

        <!-- Inline Status Notice -->
        <div id="server-status-notice" class="hidden mb-3 rounded border px-4 py-2 text-xs font-mono"></div>

        <!-- Servers Table -->
        <div class="flex-1 bg-recomp-panel border border-recomp-border rounded-lg overflow-hidden flex flex-col">
          <div class="grid grid-cols-12 bg-recomp-dark/50 border-b border-recomp-border px-4 py-2 text-[10px] font-mono text-recomp-textMuted uppercase tracking-wider font-semibold">
            <div class="col-span-5">Server Name</div>
            <div class="col-span-2">Map</div>
            <div class="col-span-2">Mode</div>
            <div class="col-span-1 text-center">Players</div>
            <div class="col-span-1 text-center">Ping</div>
            <div class="col-span-1 text-right">Action</div>
          </div>
          <div id="servers-table-body" class="flex-1 overflow-auto divide-y divide-recomp-border/40 font-mono text-xs">
            <div class="p-8 text-center text-recomp-textMuted">Scanning LAN beacons...</div>
          </div>
        </div>
      </div>
    `;

    let activeSource = "lan";

    try {
      const cfg = await invoke<{ player_name?: string; session_name?: string }>("get_game_config");
      const pn = container.querySelector<HTMLElement>("#mp-player-name") as HTMLInputElement | null;
      const sn = container.querySelector<HTMLElement>("#mp-session-name") as HTMLInputElement | null;
      if (pn && cfg.player_name) pn.value = cfg.player_name;
      if (sn && cfg.session_name) sn.value = cfg.session_name;
    } catch {
      // ignore
    }

    function renderBookmarks() {
      const bar = container.querySelector<HTMLElement>("#bookmarks-bar");
      if (!bar) return;
      const list = loadBookmarks();
      bar.innerHTML = `<span class="text-recomp-textMuted text-[10px]">QUICK CONNECT:</span>` + list
        .map((b, i) => `
          <span class="inline-flex items-center space-x-1 bg-recomp-panel border border-recomp-border rounded px-2 py-0.5">
            <button data-endpoint="${escapeHtml(b.endpoint)}" class="btn-bm-join text-recomp-accent hover:underline">${escapeHtml(b.endpoint)}</button>
            <button data-idx="${i}" class="btn-bm-del text-slate-500 hover:text-red-400">x</button>
          </span>
        `).join("");
      bar.querySelectorAll(".btn-bm-join").forEach((el) => {
        el.addEventListener("click", async () => {
          const ep = (el as HTMLElement).dataset.endpoint || "127.0.0.1:1000";
          const [ip, portStr] = ep.split(":");
          await connectToServer(ip, portStr ? parseInt(portStr, 10) : 1000);
        });
      });
      bar.querySelectorAll(".btn-bm-del").forEach((el) => {
        el.addEventListener("click", () => {
          const idx = parseInt((el as HTMLElement).dataset.idx || "0", 10);
          const cur = loadBookmarks();
          cur.splice(idx, 1);
          saveBookmarks(cur);
          renderBookmarks();
        });
      });
    }
    renderBookmarks();

    let scanRequest = 0;

    async function loadServers() {
      const body = container.querySelector<HTMLElement>("#servers-table-body");
      const notice = container.querySelector<HTMLElement>("#server-status-notice");
      if (!body || !container.isConnected) return;
      const request = ++scanRequest;
      body.innerHTML = `<div class="p-8 text-center text-recomp-textMuted font-mono animate-pulse">Scanning ${activeSource === "lan" ? "LAN & local beacons (UDP 3658/4658/5658 & 1001)" : "community master directory"}...</div>`;

      try {
        const result = await invoke<ServerDirectoryResult | ServerInfo[]>("get_servers", { source: activeSource });
        if (request !== scanRequest || !container.isConnected) return;
        const servers = Array.isArray(result) ? result : result.servers;
        const statusMsg = Array.isArray(result) ? null : result.status_message;

        if (notice && statusMsg) {
          notice.className = "mb-3 rounded border border-amber-500/30 bg-amber-950/20 px-4 py-2 text-xs font-mono text-amber-200";
          notice.innerText = statusMsg;
        } else if (notice && !notice.innerText.includes("Launching")) {
          notice.className = "hidden";
        }

        if (servers.length === 0) {
          body.innerHTML = `<div class="p-8 text-center text-recomp-textMuted font-mono">${escapeHtml(statusMsg || "No active servers discovered.")}</div>`;
          return;
        }

        body.innerHTML = servers
          .map((s) => {
            const pingColor = s.ping_ms < 50 ? "text-emerald-400" : s.ping_ms < 100 ? "text-amber-400" : "text-recomp-imperial";
            return `
              <div class="grid grid-cols-12 px-4 py-2.5 items-center hover:bg-slate-800/40 transition">
                <div class="col-span-5 flex items-center space-x-2">
                  <span class="inline-block w-1.5 h-1.5 rounded-full ${s.is_lan ? "bg-cyan-400" : "bg-emerald-400"}"></span>
                  <span class="font-bold text-white truncate">${escapeHtml(s.name)}</span>
                  <span class="text-[10px] text-slate-400">(${escapeHtml(s.ip)}:${escapeHtml(s.port)})</span>
                </div>
                <div class="col-span-2 text-recomp-textMuted truncate">${escapeHtml(s.map)}</div>
                <div class="col-span-2 text-recomp-textMuted truncate">${escapeHtml(s.mode)}</div>
                <div class="col-span-1 text-center font-semibold text-slate-300">${escapeHtml(s.players)}/${escapeHtml(s.max_players)}</div>
                <div class="col-span-1 text-center font-bold ${pingColor}">${escapeHtml(s.ping_ms)}ms</div>
                <div class="col-span-1 text-right">
                  <button data-ip="${escapeHtml(s.ip)}" data-port="${escapeHtml(s.port)}" class="btn-join-server px-2.5 py-1 rounded bg-recomp-accent hover:bg-recomp-accentHover text-slate-950 font-bold text-[10px] tracking-wider transition">
                    JOIN
                  </button>
                </div>
              </div>
            `;
          })
          .join("");

        body.querySelectorAll(".btn-join-server").forEach((btn) => {
          btn.addEventListener("click", async (e) => {
            const target = e.currentTarget as HTMLElement;
            const ip = target.dataset.ip;
            const port = parseInt(target.dataset.port || "1000", 10);
            if (ip) await connectToServer(ip, port);
          });
        });
      } catch (err: any) {
        if (request !== scanRequest || !container.isConnected) return;
        body.innerHTML = `<div class="p-8 text-center text-recomp-imperial font-mono">Failed to query servers: ${escapeHtml(err?.toString())}</div>`;
      }
    }

    async function connectToServer(ip: string, port: number, asSecondClient = false) {
      const notice = container.querySelector<HTMLElement>("#server-status-notice");
      const playerName = (container.querySelector<HTMLElement>("#mp-player-name") as HTMLInputElement)?.value?.trim() || "Trooper";
      try {
        const res = await invoke<LaunchResult>("launch_game", {
          options: {
            connect_ip: ip,
            connect_port: port,
            player_name: playerName,
            fullscreen_override: false,
            ...(asSecondClient ? { net_port_base: 2000, save_dir: "saves_p2", allow_multi_instance: true } : {}),
          },
        });
        if (notice) {
          notice.className = "mb-3 rounded border border-recomp-accent/40 bg-recomp-panel px-4 py-2 text-xs font-mono text-recomp-accent";
          notice.innerText = res?.mode === "web-preview"
            ? `Prepared launch: ${(res.args || []).join(" ")} (web preview mode)`
            : `Launching client (${asSecondClient ? "+2000 port offset" : "primary"}) -> -connect ${ip}:${port}`;
        }
      } catch (err: any) {
        if (notice) {
          notice.className = "mb-3 rounded border border-red-500/40 bg-red-950/40 px-4 py-2 text-xs font-mono text-red-300";
          notice.innerText = "Failed to launch: " + (err?.message || err?.toString());
        }
      }
    }

    container.querySelector<HTMLElement>("#btn-host-match")?.addEventListener("click", async () => {
      const notice = container.querySelector<HTMLElement>("#server-status-notice");
      const playerName = (container.querySelector<HTMLElement>("#mp-player-name") as HTMLInputElement)?.value?.trim() || "HostTrooper";
      const sessionName = (container.querySelector<HTMLElement>("#mp-session-name") as HTMLInputElement)?.value?.trim() || "SWBF2 Recomp Match";
      try {
        await invoke<LaunchResult>("launch_game", {
          options: {
            player_name: playerName,
            session_name: sessionName,
            net_port_base: 0,
            fullscreen_override: false,
          },
        });
        if (notice) {
          notice.className = "mb-3 rounded border border-emerald-500/40 bg-emerald-950/30 px-4 py-2 text-xs font-mono text-emerald-300";
          notice.innerText = `Hosted instance started ('${sessionName}' on UDP 1000, SWBF beacon 3658). Navigate to Multiplayer -> System Link -> Create inside game.`;
        }
      } catch (err: any) {
        if (notice) {
          notice.className = "mb-3 rounded border border-red-500/40 bg-red-950/40 px-4 py-2 text-xs font-mono text-red-300";
          notice.innerText = "Host launch failed: " + (err?.message || err?.toString());
        }
      }
    });

    container.querySelector<HTMLElement>("#btn-launch-client2")?.addEventListener("click", async () => {
      const raw = (container.querySelector<HTMLElement>("#direct-ip") as HTMLInputElement)?.value?.trim() || "127.0.0.1:1000";
      const [ip, portStr] = raw.split(":");
      await connectToServer(ip || "127.0.0.1", portStr ? parseInt(portStr, 10) : 1000, true);
    });

    container.querySelector<HTMLElement>("#btn-save-bookmark")?.addEventListener("click", () => {
      const raw = (container.querySelector<HTMLElement>("#direct-ip") as HTMLInputElement)?.value?.trim();
      if (!raw) return;
      const list = loadBookmarks();
      if (!list.some((b) => b.endpoint === raw)) {
        list.push({ label: raw, endpoint: raw });
        saveBookmarks(list);
        renderBookmarks();
      }
    });

    container.querySelector<HTMLElement>("#btn-direct-connect")?.addEventListener("click", async () => {
      const input = container.querySelector<HTMLElement>("#direct-ip") as HTMLInputElement;
      const raw = input?.value?.trim();
      if (!raw) return;
      const [ip, portStr] = raw.split(":");
      const port = portStr ? parseInt(portStr, 10) : 1000;
      await connectToServer(ip, port);
    });

    container.querySelector<HTMLElement>("#btn-refresh-servers")?.addEventListener("click", () => loadServers());

    const btnInternet = container.querySelector<HTMLElement>("#src-internet");
    const btnLan = container.querySelector<HTMLElement>("#src-lan");

    btnInternet?.addEventListener("click", () => {
      activeSource = "internet";
      btnInternet.className = "px-3.5 py-1.5 rounded text-xs font-mono font-bold bg-recomp-accent text-slate-950";
      if (btnLan) btnLan.className = "px-3.5 py-1.5 rounded text-xs font-mono font-bold bg-recomp-panel hover:bg-recomp-border/60 text-recomp-textMuted hover:text-white border border-recomp-border";
      loadServers();
    });

    btnLan?.addEventListener("click", () => {
      activeSource = "lan";
      btnLan.className = "px-3.5 py-1.5 rounded text-xs font-mono font-bold bg-recomp-accent text-slate-950";
      if (btnInternet) btnInternet.className = "px-3.5 py-1.5 rounded text-xs font-mono font-bold bg-recomp-panel hover:bg-recomp-border/60 text-recomp-textMuted hover:text-white border border-recomp-border";
      loadServers();
    });

    loadServers();
  },
};
