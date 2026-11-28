use serde::{Deserialize, Serialize};
use std::time::{Duration, Instant};
use tokio::net::UdpSocket;

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct ServerInfo {
    pub id: String,
    pub name: String,
    pub ip: String,
    pub port: u16,
    pub map: String,
    pub mode: String,
    pub players: u32,
    pub max_players: u32,
    pub ping_ms: u32,
    pub requires_password: bool,
    pub is_lan: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct ServerDirectoryResult {
    pub servers: Vec<ServerInfo>,
    pub master_online: bool,
    pub status_message: Option<String>,
}

#[derive(Debug, Deserialize)]
struct BeaconJson {
    #[serde(default)]
    name: String,
    #[serde(default)]
    ip: String,
    #[serde(default)]
    port: u16,
    #[serde(default)]
    map: String,
    #[serde(default)]
    mode: String,
    #[serde(default)]
    players: u32,
    #[serde(default)]
    max_players: u32,
    #[serde(default)]
    password: bool,
}

pub fn build_lan_probe_packet() -> Vec<u8> {
    let mut packet = Vec::with_capacity(9);
    packet.extend_from_slice(b"SWBF");
    packet.extend_from_slice(&[0x4C, 0x53, 0x00, 0x02]); // Xbox SWBF2 Title ID
    packet.push(0x01); // Ping / Discovery opcode
    packet
}

fn read_null_terminated_string(slice: &[u8], cursor: &mut usize) -> Option<String> {
    let start = *cursor;
    while *cursor < slice.len() && slice[*cursor] != 0 {
        *cursor += 1;
    }
    if *cursor >= slice.len() {
        return None;
    }
    let s = String::from_utf8_lossy(&slice[start..*cursor]).to_string();
    *cursor += 1; // skip null byte
    Some(s)
}

pub fn parse_lan_response_packet(
    data: &[u8],
    ip: &str,
    port: u16,
    ping_ms: u32,
) -> Option<ServerInfo> {
    if data.starts_with(b"{") {
        if let Ok(json) = serde_json::from_slice::<BeaconJson>(data) {
            let effective_ip = if ip != "0.0.0.0" && !ip.is_empty() {
                ip.to_string()
            } else if !json.ip.is_empty() && json.ip != "0.0.0.0" {
                json.ip
            } else {
                "127.0.0.1".to_string()
            };
            let effective_port = if json.port > 0 { json.port } else { port };
            let id = format!("lan_{}_{}", effective_ip.replace('.', "_"), effective_port);
            return Some(ServerInfo {
                id,
                name: if json.name.is_empty() { "SWBF2 System Link".to_string() } else { json.name },
                ip: effective_ip,
                port: effective_port,
                map: if json.map.is_empty() { "Live Lobby".to_string() } else { json.map },
                mode: if json.mode.is_empty() { "System Link".to_string() } else { json.mode },
                players: json.players.max(1),
                max_players: json.max_players.max(16),
                ping_ms,
                requires_password: json.password,
                is_lan: true,
            });
        }
        return None;
    }

    if data.len() < 8 || &data[0..4] != b"SWBF" || data[4] != 0x02 {
        return None;
    }

    let mut cursor = 5;
    let name = read_null_terminated_string(data, &mut cursor)?;
    let map = read_null_terminated_string(data, &mut cursor)?;
    let mode = read_null_terminated_string(data, &mut cursor)?;

    if cursor + 3 > data.len() {
        return None;
    }

    let players = data[cursor] as u32;
    let max_players = data[cursor + 1] as u32;
    let requires_password = data[cursor + 2] != 0;

    let id = format!("lan_{}_{}", ip.replace('.', "_"), port);

    Some(ServerInfo {
        id,
        name,
        ip: ip.to_string(),
        port,
        map,
        mode,
        players,
        max_players,
        ping_ms,
        requires_password,
        is_lan: true,
    })
}

pub async fn scan_lan_servers(timeout_ms: u64) -> Result<Vec<ServerInfo>, String> {
    let socket = UdpSocket::bind("0.0.0.0:0")
        .await
        .map_err(|e| format!("Failed to bind UDP socket: {}", e))?;

    socket
        .set_broadcast(true)
        .map_err(|e| format!("Failed to set broadcast: {}", e))?;

    let probe = build_lan_probe_packet();
    let targets = [
        "255.255.255.255:3658",
        "255.255.255.255:3074",
        "255.255.255.255:1001",
        "127.0.0.1:3658",
        "127.0.0.1:4658",
        "127.0.0.1:5658",
        "127.0.0.1:6658",
    ];
    let start_time = Instant::now();

    for target in &targets {
        let _ = socket.send_to(&probe, target).await;
    }

    let mut servers = Vec::new();
    let mut buf = [0u8; 2048];
    let deadline = Duration::from_millis(timeout_ms);

    while start_time.elapsed() < deadline {
        let remaining = deadline.saturating_sub(start_time.elapsed());
        if remaining.is_zero() {
            break;
        }

        match tokio::time::timeout(remaining, socket.recv_from(&mut buf)).await {
            Ok(Ok((len, addr))) => {
                let ping = start_time.elapsed().as_millis() as u32;
                if let Some(srv) = parse_lan_response_packet(&buf[..len], &addr.ip().to_string(), addr.port(), ping) {
                    if !servers.iter().any(|s: &ServerInfo| s.id == srv.id) {
                        servers.push(srv);
                    }
                }
            }
            _ => break,
        }
    }

    Ok(servers)
}

pub async fn query_master_directory(endpoint: &str) -> ServerDirectoryResult {
    let client = match reqwest::Client::builder()
        .timeout(Duration::from_secs(3))
        .build()
    {
        Ok(c) => c,
        Err(e) => {
            return ServerDirectoryResult {
                servers: Vec::new(),
                master_online: false,
                status_message: Some(format!("HTTP client error: {}", e)),
            };
        }
    };

    match client.get(endpoint).send().await {
        Ok(res) => {
            let status = res.status();
            if status.is_success() {
                if let Ok(servers) = res.json::<Vec<ServerInfo>>().await {
                    return ServerDirectoryResult {
                        servers,
                        master_online: true,
                        status_message: None,
                    };
                }
            }
            ServerDirectoryResult {
                servers: Vec::new(),
                master_online: false,
                status_message: Some(format!("Directory endpoint returned HTTP {}. Use LAN Scan or Direct IP (127.0.0.1:1000).", status)),
            }
        }
        Err(_) => ServerDirectoryResult {
            servers: Vec::new(),
            master_online: false,
            status_message: Some("Community master server unreachable/offline. Use LAN System Link Discovery, Host Match, or Direct IP.".to_string()),
        },
    }
}

pub async fn query_master_server(endpoint: &str) -> Result<Vec<ServerInfo>, String> {
    Ok(query_master_directory(endpoint).await.servers)
}

#[tauri::command]
pub async fn get_servers(source: String) -> Result<ServerDirectoryResult, String> {
    if source == "lan" {
        let servers = scan_lan_servers(1000).await?;
        let msg = if servers.is_empty() {
            Some("No active LAN or local SWBF2 Recomp lobbies detected on UDP 3658/4658/5658 or 1001.".to_string())
        } else {
            None
        };
        Ok(ServerDirectoryResult {
            servers,
            master_online: true,
            status_message: msg,
        })
    } else {
        Ok(query_master_directory("https://master.swbf2recomp.org/api/v1/servers").await)
    }
}
