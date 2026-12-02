use serde::Deserialize;
use std::{
    collections::HashMap,
    fs,
    io::{BufRead, BufReader, Read, Write},
    net::{TcpListener, TcpStream, UdpSocket},
    path::PathBuf,
    process::{Command, Stdio},
    sync::{
        atomic::{AtomicBool, AtomicU64, Ordering},
        mpsc, Arc, Condvar, Mutex,
    },
    thread,
    time::{Duration, Instant, SystemTime, UNIX_EPOCH},
};
use tungstenite::{connect, Message};

const VIDEO_WIDTH: u32 = 320;
const VIDEO_HEIGHT: u32 = 240;
const VIDEO_FPS: u64 = 15;
const JPEG_QUALITY: &str = "26";
const MAX_JPEG_BYTES: usize = 32 * 1024;
const AUDIO_SAMPLE_RATE: u64 = 24000;
const AUDIO_SAMPLES_PER_PACKET: usize = 960;
const AUDIO_PACKET_BYTES: usize = AUDIO_SAMPLES_PER_PACKET * 2;
const DISCOVERY_PORT: u16 = 8764;
const DISCOVERY_MAGIC: &[u8] = b"DISCOVER_XIAOZHI_GATEWAY";
const DEFAULT_ESP_IP: &str = "192.168.1.5";
const DEFAULT_FFMPEG: &str = r"C:\Users\Admin\AppData\Local\Programs\Python\Python314\Lib\site-packages\imageio_ffmpeg\binaries\ffmpeg-win-x86_64-v7.1.exe";
const DEFAULT_YTDLP: &str = r"C:\Users\Admin\AppData\Local\Programs\Python\Python314\Scripts\yt-dlp.exe";
const USER_AGENT: &str = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";

const RECOMMEND_TOPICS: &[&str] = &[
    "Nhạc Trẻ V-Pop Hot Nhất 2026",
    "Lofi Chill Học Bài Không Lời",
    "Nhạc Remix TikTok Hay Nhất",
    "Acoustic Việt Nam Thư Giãn",
    "Review Công Nghệ Mới Nhất",
    "Top Hits Nhạc Âu Mỹ Chill",
    "Podcast Chữa Lành Thư Giãn",
    "Nhạc Piano Không Lời Ngủ Ngon",
];

#[derive(Clone)]
struct ResolvedMedia {
    title: String,
    video_url: String,
    audio_url: String,
    video_headers: HashMap<String, String>,
    audio_headers: HashMap<String, String>,
    duration_sec: u64,
    cached_at: Instant,
}

struct WorkerState {
    stop_flag: AtomicBool,
    paused: Mutex<bool>,
    pause_cv: Condvar,
    frames_sent: AtomicU64,
    frames_dropped: AtomicU64,
    audio_sent: AtomicU64,
    position_ms: AtomicU64,
    duration_sec: AtomicU64,
    state_label: Mutex<String>,
    message_label: Mutex<String>,
    error_label: Mutex<String>,
    video_id: Mutex<String>,
    title: Mutex<String>,
    device_ip: Mutex<String>,
    worker_thread: Mutex<Option<thread::JoinHandle<()>>>,
    media_cache: Mutex<HashMap<String, ResolvedMedia>>,
}

impl Default for WorkerState {
    fn default() -> Self {
        Self {
            stop_flag: AtomicBool::new(false),
            paused: Mutex::new(false),
            pause_cv: Condvar::new(),
            frames_sent: AtomicU64::new(0),
            frames_dropped: AtomicU64::new(0),
            audio_sent: AtomicU64::new(0),
            position_ms: AtomicU64::new(0),
            duration_sec: AtomicU64::new(0),
            state_label: Mutex::new("idle".to_string()),
            message_label: Mutex::new("Chưa phát video".to_string()),
            error_label: Mutex::new(String::new()),
            video_id: Mutex::new(String::new()),
            title: Mutex::new(String::new()),
            device_ip: Mutex::new(DEFAULT_ESP_IP.to_string()),
            worker_thread: Mutex::new(None),
            media_cache: Mutex::new(HashMap::new()),
        }
    }
}

#[derive(Deserialize)]
struct PlayRequest {
    video_id: String,
    #[serde(default)]
    device_ip: String,
    #[serde(default)]
    start_sec: f64,
}

#[derive(Deserialize)]
struct SeekRequest {
    #[serde(default)]
    position_sec: f64,
}

fn find_ffmpeg() -> String {
    if let Ok(p) = std::env::var("FFMPEG_PATH") {
        if PathBuf::from(&p).is_file() {
            return p;
        }
    }
    if PathBuf::from(DEFAULT_FFMPEG).is_file() {
        return DEFAULT_FFMPEG.to_string();
    }
    "ffmpeg".to_string()
}

fn find_ytdlp() -> String {
    if let Ok(p) = std::env::var("YTDLP_PATH") {
        if PathBuf::from(&p).is_file() {
            return p;
        }
    }
    if PathBuf::from(DEFAULT_YTDLP).is_file() {
        return DEFAULT_YTDLP.to_string();
    }
    "yt-dlp".to_string()
}

fn get_local_lan_ip() -> String {
    if let Ok(sock) = UdpSocket::bind("0.0.0.0:0") {
        if sock.connect("8.8.8.8:80").is_ok() {
            if let Ok(addr) = sock.local_addr() {
                return addr.ip().to_string();
            }
        }
    }
    "127.0.0.1".to_string()
}

fn url_decode(s: &str) -> String {
    let mut out = Vec::with_capacity(s.len());
    let bytes = s.as_bytes();
    let mut i = 0;
    while i < bytes.len() {
        match bytes[i] {
            b'+' => {
                out.push(b' ');
                i += 1;
            }
            b'%' if i + 2 < bytes.len() => {
                if let (Some(h), Some(l)) = (
                    (bytes[i + 1] as char).to_digit(16),
                    (bytes[i + 2] as char).to_digit(16),
                ) {
                    out.push(((h << 4) | l) as u8);
                    i += 3;
                } else {
                    out.push(bytes[i]);
                    i += 1;
                }
            }
            b => {
                out.push(b);
                i += 1;
            }
        }
    }
    String::from_utf8_lossy(&out).to_string()
}

fn parse_query_param(query: &str, key: &str) -> Option<String> {
    for pair in query.split('&') {
        if let Some((k, v)) = pair.split_once('=') {
            if k == key {
                return Some(url_decode(v));
            }
        }
    }
    None
}

fn pseudo_rand_usize(bound: usize) -> usize {
    if bound <= 1 {
        return 0;
    }
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .subsec_nanos() as usize;
    nanos % bound
}

fn shuffle_vec<T>(items: &mut Vec<T>) {
    let n = items.len();
    if n <= 1 {
        return;
    }
    let mut seed = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos() as u64
        | 1;
    for i in (1..n).rev() {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        let j = (seed as usize) % (i + 1);
        items.swap(i, j);
    }
}

fn run_ytdlp_search(query: &str) -> Result<Vec<serde_json::Value>, String> {
    let q_lower = query.trim().to_lowercase();
    let is_recommend =
        q_lower == "lofi chill nhạc trẻ v-pop" || q_lower == "__recommend__" || q_lower == "đề xuất";
    let actual_query = if is_recommend {
        RECOMMEND_TOPICS[pseudo_rand_usize(RECOMMEND_TOPICS.len())].to_string()
    } else {
        query.trim().to_string()
    };
    let limit = if is_recommend { 20 } else { 10 };

    let ytdlp = find_ytdlp();
    let mut cmd = Command::new(&ytdlp);
    cmd.args([
        "--dump-single-json",
        "--flat-playlist",
        "--no-warnings",
        "--no-check-certificates",
        "--quiet",
        &format!("ytsearch{}:{}", limit, actual_query),
    ]);
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        cmd.creation_flags(0x0800_0000);
    }
    let out = cmd.output().map_err(|e| format!("yt-dlp error: {}", e))?;
    if !out.status.success() {
        let err = String::from_utf8_lossy(&out.stderr).trim().to_string();
        return Err(if err.is_empty() {
            "yt-dlp search failed".to_string()
        } else {
            err
        });
    }
    let root: serde_json::Value =
        serde_json::from_slice(&out.stdout).map_err(|e| format!("JSON parse error: {}", e))?;
    let mut videos = Vec::new();
    if let Some(entries) = root.get("entries").and_then(|v| v.as_array()) {
        for entry in entries {
            let id = entry.get("id").and_then(|v| v.as_str()).unwrap_or("").trim();
            let title = entry
                .get("title")
                .and_then(|v| v.as_str())
                .unwrap_or("")
                .trim();
            if id.len() != 11 || title.is_empty() {
                continue;
            }
            let channel = entry
                .get("channel")
                .or_else(|| entry.get("uploader"))
                .and_then(|v| v.as_str())
                .unwrap_or("YouTube")
                .trim();
            let mut thumb = entry
                .get("thumbnail")
                .and_then(|v| v.as_str())
                .unwrap_or("")
                .to_string();
            if thumb.is_empty() {
                if let Some(arr) = entry.get("thumbnails").and_then(|v| v.as_array()) {
                    if let Some(last) = arr.last() {
                        thumb = last
                            .get("url")
                            .and_then(|v| v.as_str())
                            .unwrap_or("")
                            .to_string();
                    }
                }
            }
            let dur = entry
                .get("duration")
                .and_then(|v| v.as_f64())
                .unwrap_or(0.0) as u64;
            videos.push(serde_json::json!({
                "id": id,
                "title": title.chars().take(240).collect::<String>(),
                "channel": channel.chars().take(120).collect::<String>(),
                "thumbnail": thumb,
                "duration_seconds": dur,
                "url": format!("https://www.youtube.com/watch?v={}", id),
            }));
        }
    }
    if is_recommend && videos.len() > 1 {
        shuffle_vec(&mut videos);
        videos.truncate(10);
    }
    Ok(videos)
}

fn extract_headers(val: Option<&serde_json::Value>) -> HashMap<String, String> {
    let mut map = HashMap::new();
    if let Some(obj) = val.and_then(|v| v.as_object()) {
        for (k, v) in obj {
            let kl = k.to_lowercase();
            if matches!(
                kl.as_str(),
                "user-agent" | "accept" | "accept-language" | "referer" | "origin"
            ) {
                if let Some(s) = v.as_str() {
                    if !s.contains('\r') && !s.contains('\n') {
                        map.insert(k.clone(), s.to_string());
                    }
                }
            }
        }
    }
    map
}

fn resolve_media(state: &Arc<WorkerState>, video_id: &str) -> Result<ResolvedMedia, String> {
    {
        let cache = state.media_cache.lock().unwrap();
        if let Some(item) = cache.get(video_id) {
            if item.cached_at.elapsed() < Duration::from_secs(300) {
                return Ok(item.clone());
            }
        }
    }

    let ytdlp = find_ytdlp();
    let mut cmd = Command::new(&ytdlp);
    cmd.args([
        "-j",
        "--no-playlist",
        "--no-warnings",
        "--no-check-certificates",
        "--quiet",
        "-f",
        "(bestvideo[vcodec^=avc1][height<=360]/bestvideo[height<=360])+bestaudio/best",
        "--js-runtimes",
        "node",
        &format!("https://www.youtube.com/watch?v={}", video_id),
    ]);
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        cmd.creation_flags(0x0800_0000);
    }
    let out = cmd.output().map_err(|e| format!("yt-dlp error: {}", e))?;
    if !out.status.success() {
        let err = String::from_utf8_lossy(&out.stderr).trim().to_string();
        return Err(if err.is_empty() {
            "Không lấy được luồng video từ YouTube".to_string()
        } else {
            err
        });
    }
    let info: serde_json::Value =
        serde_json::from_slice(&out.stdout).map_err(|e| format!("JSON parse error: {}", e))?;

    let mut video_fmt: Option<&serde_json::Value> = None;
    let mut audio_fmt: Option<&serde_json::Value> = None;
    if let Some(fmts) = info.get("requested_formats").and_then(|v| v.as_array()) {
        for f in fmts {
            if video_fmt.is_none()
                && f.get("vcodec").and_then(|v| v.as_str()).unwrap_or("none") != "none"
            {
                video_fmt = Some(f);
            }
            if audio_fmt.is_none()
                && f.get("acodec").and_then(|v| v.as_str()).unwrap_or("none") != "none"
            {
                audio_fmt = Some(f);
            }
        }
    } else {
        if info.get("vcodec").and_then(|v| v.as_str()).unwrap_or("none") != "none" {
            video_fmt = Some(&info);
        }
        if info.get("acodec").and_then(|v| v.as_str()).unwrap_or("none") != "none" {
            audio_fmt = Some(&info);
        }
    }

    let vf = video_fmt.ok_or("Video không có luồng hình tương thích")?;
    let af = audio_fmt.ok_or("Video không có luồng âm thanh tương thích")?;
    let video_url = vf.get("url").and_then(|v| v.as_str()).unwrap_or("").to_string();
    let audio_url = af.get("url").and_then(|v| v.as_str()).unwrap_or("").to_string();
    if video_url.is_empty() || audio_url.is_empty() {
        return Err("YouTube không trả về URL media".to_string());
    }

    let resolved = ResolvedMedia {
        title: info
            .get("title")
            .and_then(|v| v.as_str())
            .unwrap_or(video_id)
            .chars()
            .take(240)
            .collect(),
        video_url,
        audio_url,
        video_headers: extract_headers(vf.get("http_headers")),
        audio_headers: extract_headers(af.get("http_headers")),
        duration_sec: info.get("duration").and_then(|v| v.as_f64()).unwrap_or(0.0) as u64,
        cached_at: Instant::now(),
    };

    state
        .media_cache
        .lock()
        .unwrap()
        .insert(video_id.to_string(), resolved.clone());
    Ok(resolved)
}

fn stop_worker(state: &Arc<WorkerState>) {
    state.stop_flag.store(true, Ordering::SeqCst);
    {
        let mut p = state.paused.lock().unwrap();
        *p = false;
        state.pause_cv.notify_all();
    }
    if let Some(handle) = state.worker_thread.lock().unwrap().take() {
        let _ = handle.join();
    }
    *state.state_label.lock().unwrap() = "stopped".to_string();
    *state.message_label.lock().unwrap() = "Đã dừng video".to_string();
}

fn apply_input_args(
    cmd: &mut Command,
    source_url: &str,
    headers: &HashMap<String, String>,
    start_sec: f64,
) {
    if source_url.starts_with("http://") || source_url.starts_with("https://") {
        let header_lines: Vec<String> = headers
            .iter()
            .filter(|(k, _)| !k.eq_ignore_ascii_case("user-agent"))
            .map(|(k, v)| format!("{}: {}", k, v))
            .collect();
        if !header_lines.is_empty() {
            cmd.args(["-headers", &format!("{}\r\n", header_lines.join("\r\n"))]);
        }
        let ua = headers
            .get("User-Agent")
            .or_else(|| headers.get("user-agent"))
            .map(|s| s.as_str())
            .unwrap_or(USER_AGENT);
        cmd.args(["-user_agent", ua]);
        cmd.args([
            "-reconnect",
            "1",
            "-reconnect_streamed",
            "1",
            "-reconnect_on_network_error",
            "1",
            "-reconnect_delay_max",
            "5",
            "-rw_timeout",
            "8000000",
        ]);
    }
    if start_sec > 0.5 {
        cmd.args(["-ss", &format!("{:.1}", start_sec)]);
    }
    cmd.args(["-i", source_url]);
}

fn wait_if_paused(state: &Arc<WorkerState>) -> Duration {
    let mut paused_guard = state.paused.lock().unwrap();
    if !*paused_guard {
        return Duration::ZERO;
    }
    let pause_start = Instant::now();
    while *paused_guard && !state.stop_flag.load(Ordering::Relaxed) {
        let (g, _) = state
            .pause_cv
            .wait_timeout(paused_guard, Duration::from_millis(80))
            .unwrap();
        paused_guard = g;
    }
    pause_start.elapsed()
}

fn run_av_session(state: Arc<WorkerState>, video_id: String, device_ip: String, start_sec: f64) {
    *state.state_label.lock().unwrap() = "starting".to_string();
    *state.message_label.lock().unwrap() = "Đang lấy luồng YouTube (Rust)".to_string();
    *state.error_label.lock().unwrap() = String::new();

    let media = match resolve_media(&state, &video_id) {
        Ok(m) => m,
        Err(e) => {
            *state.state_label.lock().unwrap() = "error".to_string();
            *state.message_label.lock().unwrap() = e.clone();
            *state.error_label.lock().unwrap() = e;
            return;
        }
    };

    if state.stop_flag.load(Ordering::Relaxed) {
        return;
    }

    *state.title.lock().unwrap() = media.title.clone();
    state.duration_sec.store(media.duration_sec, Ordering::Relaxed);
    *state.state_label.lock().unwrap() = "connecting".to_string();
    *state.message_label.lock().unwrap() = "Đang kết nối ESP32".to_string();

    let host = if device_ip.contains(':') {
        format!("[{}]", device_ip)
    } else {
        device_ip.clone()
    };
    let ws_url = format!("ws://{}/api/youtube/stream", host);

    let (mut ws, _) = match connect(&ws_url) {
        Ok(pair) => pair,
        Err(e) => {
            let msg = format!("Không kết nối được ESP32: {}", e);
            *state.state_label.lock().unwrap() = "error".to_string();
            *state.message_label.lock().unwrap() = msg.clone();
            *state.error_label.lock().unwrap() = msg;
            return;
        }
    };
    if let tungstenite::stream::MaybeTlsStream::Plain(ref stream) = ws.get_ref() {
        let _ = stream.set_nodelay(true);
    }

    let ffmpeg = find_ffmpeg();

    // Stage 1: Decoupled Decoder -> writes transcoded streams to fixed local temp files
    // so YouTube CDN bursts/stalls never affect real-time ESP32 transmission.
    let tmp_dir = std::env::temp_dir();
    let audio_file_path = tmp_dir.join("xiaozhi_yt_audio.s16");
    let video_file_path = tmp_dir.join("xiaozhi_yt_video.mjpeg");
    let _ = fs::File::create(&audio_file_path);
    let _ = fs::File::create(&video_file_path);

    let audio_out_file = match fs::File::create(&audio_file_path) {
        Ok(f) => f,
        Err(e) => {
            *state.state_label.lock().unwrap() = "error".to_string();
            *state.error_label.lock().unwrap() = format!("Audio buffer file error: {}", e);
            return;
        }
    };
    let video_out_file = match fs::File::create(&video_file_path) {
        Ok(f) => f,
        Err(e) => {
            *state.state_label.lock().unwrap() = "error".to_string();
            *state.error_label.lock().unwrap() = format!("Video buffer file error: {}", e);
            return;
        }
    };

    let mut acmd = Command::new(&ffmpeg);
    acmd.args(["-hide_banner", "-loglevel", "error", "-nostdin"]);
    apply_input_args(&mut acmd, &media.audio_url, &media.audio_headers, start_sec);
    acmd.args([
        "-map",
        "0:a:0",
        "-vn",
        "-ac",
        "1",
        "-ar",
        &AUDIO_SAMPLE_RATE.to_string(),
        "-acodec",
        "pcm_s16le",
        "-f",
        "s16le",
        "-flush_packets",
        "1",
        "pipe:1",
    ]);
    acmd.stdout(Stdio::from(audio_out_file)).stderr(Stdio::null());
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        acmd.creation_flags(0x0800_0000);
    }
    let mut achild = match acmd.spawn() {
        Ok(c) => c,
        Err(e) => {
            *state.state_label.lock().unwrap() = "error".to_string();
            *state.error_label.lock().unwrap() = format!("FFmpeg audio error: {}", e);
            return;
        }
    };

    let vf = format!(
        "scale={}:{}:force_original_aspect_ratio=increase:flags=bilinear,crop={}:{}:(iw-ow)/2:(ih-oh)/2,setsar=1,fps={}",
        VIDEO_WIDTH, VIDEO_HEIGHT, VIDEO_WIDTH, VIDEO_HEIGHT, VIDEO_FPS
    );
    let mut vcmd = Command::new(&ffmpeg);
    vcmd.args(["-hide_banner", "-loglevel", "error", "-nostdin"]);
    apply_input_args(&mut vcmd, &media.video_url, &media.video_headers, start_sec);
    vcmd.args([
        "-map",
        "0:v:0",
        "-an",
        "-vf",
        &vf,
        "-q:v",
        JPEG_QUALITY,
        "-threads",
        "4",
        "-f",
        "image2pipe",
        "-vcodec",
        "mjpeg",
        "-flush_packets",
        "1",
        "pipe:1",
    ]);
    vcmd.stdout(Stdio::from(video_out_file)).stderr(Stdio::null());
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        vcmd.creation_flags(0x0800_0000);
    }
    let mut vchild = match vcmd.spawn() {
        Ok(c) => c,
        Err(e) => {
            let _ = achild.kill();
            *state.state_label.lock().unwrap() = "error".to_string();
            *state.error_label.lock().unwrap() = format!("FFmpeg video error: {}", e);
            return;
        }
    };

    // Wait briefly until decoder has pre-buffered ~0.6s of audio + video before starting Stage 2
    *state.message_label.lock().unwrap() = "Đang đệm trước dữ liệu giải mã...".to_string();
    let prebuf_deadline = Instant::now() + Duration::from_secs(6);
    while !state.stop_flag.load(Ordering::Relaxed) && Instant::now() < prebuf_deadline {
        let a_sz = fs::metadata(&audio_file_path).map(|m| m.len()).unwrap_or(0);
        let v_sz = fs::metadata(&video_file_path).map(|m| m.len()).unwrap_or(0);
        if a_sz >= (AUDIO_PACKET_BYTES as u64 * 12) && v_sz >= 8192 {
            break;
        }
        thread::sleep(Duration::from_millis(50));
    }

    *state.state_label.lock().unwrap() = "playing".to_string();
    *state.message_label.lock().unwrap() = "Đang phát mượt (Giải mã & Truyền tách rời)".to_string();

    let decoder_done = Arc::new(AtomicBool::new(false));
    let epoch_lock: Arc<(Mutex<Option<Instant>>, Condvar)> =
        Arc::new((Mutex::new(None), Condvar::new()));
    let (audio_tx, audio_rx) = mpsc::sync_channel::<Vec<u8>>(32);
    let (video_tx, video_rx) = mpsc::sync_channel::<Vec<u8>>(16);

    // Stage 2A: Smooth Audio Reader from decoded file
    let a_state = Arc::clone(&state);
    let a_epoch = Arc::clone(&epoch_lock);
    let a_path = audio_file_path.clone();
    let a_done = Arc::clone(&decoder_done);
    let a_handle = thread::spawn(move || {
        let Ok(mut af) = fs::File::open(&a_path) else {
            return;
        };
        let mut packet = vec![0u8; AUDIO_PACKET_BYTES];
        let mut filled = 0usize;
        let mut first_packet_at: Option<Instant> = None;
        let mut paused_total = Duration::ZERO;
        let mut packet_idx: u64 = 0;
        let pkt_interval =
            Duration::from_secs_f64(AUDIO_SAMPLES_PER_PACKET as f64 / AUDIO_SAMPLE_RATE as f64);

        while !a_state.stop_flag.load(Ordering::Relaxed) {
            paused_total += wait_if_paused(&a_state);
            if a_state.stop_flag.load(Ordering::Relaxed) {
                break;
            }
            match af.read(&mut packet[filled..]) {
                Ok(0) => {
                    if a_done.load(Ordering::Acquire) {
                        break;
                    }
                    thread::sleep(Duration::from_millis(15));
                    continue;
                }
                Ok(n) => {
                    filled += n;
                    if filled < AUDIO_PACKET_BYTES {
                        continue;
                    }
                    filled = 0;
                }
                Err(_) => break,
            }
            let base = *first_packet_at.get_or_insert_with(|| {
                let now = Instant::now();
                let (lock, cv) = &*a_epoch;
                *lock.lock().unwrap() = Some(now);
                cv.notify_all();
                now
            });
            let pts_ms = ((packet_idx as f64)
                * (AUDIO_SAMPLES_PER_PACKET as f64 * 1000.0 / AUDIO_SAMPLE_RATE as f64))
                .round() as u32;
            let target_t = base + paused_total + pkt_interval.mul_f64(packet_idx as f64);
            packet_idx += 1;

            let send_at = target_t.checked_sub(Duration::from_millis(200)).unwrap_or(target_t);
            let now = Instant::now();
            if send_at > now + Duration::from_millis(2) {
                thread::sleep(send_at - now);
            }

            let mut payload = Vec::with_capacity(5 + AUDIO_PACKET_BYTES);
            payload.push(0x41);
            payload.extend_from_slice(&pts_ms.to_be_bytes());
            payload.extend_from_slice(&packet);
            if audio_tx.send(payload).is_err() {
                break;
            }
            a_state.position_ms.store(
                (start_sec * 1000.0).round() as u64 + pts_ms as u64,
                Ordering::Relaxed,
            );
        }
    });

    // Stage 2B: Smooth Video Reader from decoded MJPEG file
    let v_state = Arc::clone(&state);
    let v_epoch = Arc::clone(&epoch_lock);
    let v_path = video_file_path.clone();
    let v_done = Arc::clone(&decoder_done);
    let v_handle = thread::spawn(move || {
        let Ok(mut vf_reader) = fs::File::open(&v_path) else {
            return;
        };
        let frame_interval = Duration::from_secs_f64(1.0 / VIDEO_FPS as f64);
        let mut first_frame_at: Option<Instant> = None;
        let mut paused_total = Duration::ZERO;
        let mut frame_idx: u64 = 0;
        let mut buf: Vec<u8> = Vec::with_capacity(64 * 1024);
        let mut chunk = [0u8; 8192];

        {
            let (lock, cv) = &*v_epoch;
            let mut g = lock.lock().unwrap();
            if g.is_none() {
                let (ng, _) = cv.wait_timeout(g, Duration::from_secs(4)).unwrap();
                g = ng;
            }
            if let Some(ep) = *g {
                first_frame_at = Some(ep + Duration::from_millis(200));
            }
        }

        while !v_state.stop_flag.load(Ordering::Relaxed) {
            let n = match vf_reader.read(&mut chunk) {
                Ok(0) => {
                    if v_done.load(Ordering::Acquire) {
                        break;
                    }
                    thread::sleep(Duration::from_millis(15));
                    continue;
                }
                Ok(n) => n,
                Err(_) => break,
            };
            buf.extend_from_slice(&chunk[..n]);

            loop {
                if v_state.stop_flag.load(Ordering::Relaxed) {
                    break;
                }
                let Some(start) = buf.windows(2).position(|w| w == [0xFF, 0xD8]) else {
                    if buf.len() > 1 {
                        let keep = buf[buf.len() - 1];
                        buf.clear();
                        buf.push(keep);
                    }
                    break;
                };
                let search_from = start + 2;
                let Some(rel_end) = buf[search_from..].windows(2).position(|w| w == [0xFF, 0xD9])
                else {
                    if start > 0 {
                        buf.drain(..start);
                    }
                    if buf.len() > MAX_JPEG_BYTES * 2 {
                        buf.clear();
                    }
                    break;
                };
                let end = search_from + rel_end + 2;
                let jpeg_len = end - start;

                paused_total += wait_if_paused(&v_state);
                if v_state.stop_flag.load(Ordering::Relaxed) {
                    break;
                }

                let base = *first_frame_at.get_or_insert_with(Instant::now);
                let pts_ms = ((frame_idx as f64) * (1000.0 / VIDEO_FPS as f64)).round() as u32;
                let target_t = base + paused_total + frame_interval.mul_f64(frame_idx as f64);
                frame_idx += 1;

                if jpeg_len > MAX_JPEG_BYTES {
                    v_state.frames_dropped.fetch_add(1, Ordering::Relaxed);
                    buf.drain(..end);
                    continue;
                }

                let now = Instant::now();
                if target_t > now + Duration::from_millis(1) {
                    thread::sleep(target_t - now);
                }

                let mut payload = Vec::with_capacity(5 + jpeg_len);
                payload.push(0x56);
                payload.extend_from_slice(&pts_ms.to_be_bytes());
                payload.extend_from_slice(&buf[start..end]);
                buf.drain(..end);

                if video_tx.send(payload).is_err() {
                    return;
                }
            }
        }
    });

    // Monitor decoder completion without blocking Stage 2
    let d_done = Arc::clone(&decoder_done);
    let d_stop = Arc::new(AtomicBool::new(false));
    let d_stop_c = Arc::clone(&d_stop);
    let monitor_handle = thread::spawn(move || {
        while !d_stop_c.load(Ordering::Relaxed) {
            let a_exited = achild.try_wait().ok().flatten().is_some();
            let v_exited = vchild.try_wait().ok().flatten().is_some();
            if a_exited && v_exited {
                d_done.store(true, Ordering::Release);
                break;
            }
            thread::sleep(Duration::from_millis(200));
        }
        let _ = achild.kill();
        let _ = vchild.kill();
        let _ = achild.wait();
        let _ = vchild.wait();
    });

    while !state.stop_flag.load(Ordering::Relaxed) {
        let mut did_work = false;
        while let Ok(apkt) = audio_rx.try_recv() {
            if ws.send(Message::Binary(apkt)).is_err() {
                state.stop_flag.store(true, Ordering::Relaxed);
                break;
            }
            state.audio_sent.fetch_add(1, Ordering::Relaxed);
            did_work = true;
        }
        if state.stop_flag.load(Ordering::Relaxed) {
            break;
        }
        if let Ok(vpkt) = video_rx.try_recv() {
            if ws.send(Message::Binary(vpkt)).is_err() {
                state.stop_flag.store(true, Ordering::Relaxed);
                break;
            }
            state.frames_sent.fetch_add(1, Ordering::Relaxed);
            did_work = true;
        }
        if !did_work {
            if a_handle.is_finished() && v_handle.is_finished() {
                break;
            }
            thread::sleep(Duration::from_millis(2));
        }
    }

    state.stop_flag.store(true, Ordering::SeqCst);
    d_stop.store(true, Ordering::Relaxed);
    drop(audio_rx);
    drop(video_rx);
    let _ = ws.send(Message::Text(r#"{"type":"stop"}"#.to_string()));
    let _ = ws.close(None);
    let _ = a_handle.join();
    let _ = v_handle.join();
    let _ = monitor_handle.join();
    *state.state_label.lock().unwrap() = "stopped".to_string();
    *state.message_label.lock().unwrap() = "Đã dừng video".to_string();
}

fn start_play(state: &Arc<WorkerState>, video_id: String, device_ip: String, start_sec: f64) {
    stop_worker(state);
    state.stop_flag.store(false, Ordering::SeqCst);
    *state.paused.lock().unwrap() = false;
    state.frames_sent.store(0, Ordering::Relaxed);
    state.frames_dropped.store(0, Ordering::Relaxed);
    state.audio_sent.store(0, Ordering::Relaxed);
    state.position_ms.store((start_sec * 1000.0).round() as u64, Ordering::Relaxed);
    *state.video_id.lock().unwrap() = video_id.clone();
    *state.device_ip.lock().unwrap() = device_ip.clone();
    *state.state_label.lock().unwrap() = "starting".to_string();

    let sc = Arc::clone(state);
    let handle = thread::spawn(move || {
        run_av_session(sc, video_id, device_ip, start_sec);
    });
    *state.worker_thread.lock().unwrap() = Some(handle);
}

fn write_response(
    stream: &mut TcpStream,
    status: u16,
    status_text: &str,
    content_type: &str,
    body: &[u8],
) {
    let header = format!(
        "HTTP/1.1 {} {}\r\nContent-Type: {}\r\nContent-Length: {}\r\nAccess-Control-Allow-Origin: *\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
        status,
        status_text,
        content_type,
        body.len()
    );
    let _ = stream.write_all(header.as_bytes());
    let _ = stream.write_all(body);
    let _ = stream.flush();
}

fn write_json(stream: &mut TcpStream, status: u16, status_text: &str, body: &str) {
    write_response(
        stream,
        status,
        status_text,
        "application/json; charset=utf-8",
        body.as_bytes(),
    );
}

fn proxy_to_esp(stream: &mut TcpStream, esp_ip: &str, method: &str, path_and_query: &str, body: &[u8]) {
    let addr = format!("{}:80", esp_ip);
    let Ok(mut esp) = TcpStream::connect_timeout(
        &addr.parse().unwrap_or_else(|_| "192.168.1.5:80".parse().unwrap()),
        Duration::from_secs(3),
    ) else {
        write_json(stream, 502, "Bad Gateway", r#"{"ok":false,"error":"ESP32 unreachable"}"#);
        return;
    };
    let _ = esp.set_read_timeout(Some(Duration::from_secs(4)));
    let req = if body.is_empty() {
        format!(
            "{} {} HTTP/1.1\r\nHost: {}\r\nConnection: close\r\n\r\n",
            method, path_and_query, esp_ip
        )
    } else {
        format!(
            "{} {} HTTP/1.1\r\nHost: {}\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n",
            method, path_and_query, esp_ip, body.len()
        )
    };
    let _ = esp.write_all(req.as_bytes());
    if !body.is_empty() {
        let _ = esp.write_all(body);
    }
    let mut resp_bytes = Vec::new();
    let _ = esp.read_to_end(&mut resp_bytes);
    if let Some(pos) = resp_bytes.windows(4).position(|w| w == b"\r\n\r\n") {
        let json_body = &resp_bytes[pos + 4..];
        write_response(stream, 200, "OK", "application/json; charset=utf-8", json_body);
    } else {
        write_json(stream, 200, "OK", r#"{"ok":true}"#);
    }
}

fn handle_client(mut stream: TcpStream, state: Arc<WorkerState>) {
    let _ = stream.set_read_timeout(Some(Duration::from_secs(5)));
    let mut reader = BufReader::new(stream.try_clone().unwrap());
    let mut request_line = String::new();
    if reader.read_line(&mut request_line).unwrap_or(0) == 0 {
        return;
    }
    let parts: Vec<&str> = request_line.trim().split_whitespace().collect();
    if parts.len() < 2 {
        return;
    }
    let method = parts[0];
    let full_path = parts[1];
    let (path, query) = full_path.split_once('?').unwrap_or((full_path, ""));

    let mut content_length: usize = 0;
    loop {
        let mut line = String::new();
        if reader.read_line(&mut line).unwrap_or(0) == 0 {
            break;
        }
        let trimmed = line.trim();
        if trimmed.is_empty() {
            break;
        }
        if let Some((k, v)) = trimmed.split_once(':') {
            if k.trim().eq_ignore_ascii_case("content-length") {
                content_length = v.trim().parse().unwrap_or(0);
            }
        }
    }

    let mut body_bytes = vec![0u8; content_length.min(1024 * 1024)];
    if !body_bytes.is_empty() && reader.read_exact(&mut body_bytes).is_err() {
        return;
    }

    if method == "OPTIONS" {
        write_response(&mut stream, 204, "No Content", "text/plain", b"");
        return;
    }

    match (method, path) {
        ("GET", "/health") => {
            let esp_ip = state.device_ip.lock().unwrap().clone();
            let json = serde_json::json!({
                "ok": true,
                "engine": "rust",
                "media_dependencies": true,
                "gateway_ip": get_local_lan_ip(),
                "esp_ip": esp_ip,
                "public_url": "",
                "state": state.state_label.lock().unwrap().clone(),
                "audio_sent": state.audio_sent.load(Ordering::Relaxed),
                "frames_sent": state.frames_sent.load(Ordering::Relaxed),
                "frames_dropped": state.frames_dropped.load(Ordering::Relaxed),
                "position_seconds": state.position_ms.load(Ordering::Relaxed) / 1000,
            })
            .to_string();
            write_json(&mut stream, 200, "OK", &json);
        }
        ("GET", "/api/status") => {
            let json = serde_json::json!({
                "ok": true,
                "engine": "rust",
                "state": state.state_label.lock().unwrap().clone(),
                "paused": *state.paused.lock().unwrap(),
                "video_id": state.video_id.lock().unwrap().clone(),
                "title": state.title.lock().unwrap().clone(),
                "device_ip": state.device_ip.lock().unwrap().clone(),
                "message": state.message_label.lock().unwrap().clone(),
                "error": state.error_label.lock().unwrap().clone(),
                "video_frames": state.frames_sent.load(Ordering::Relaxed),
                "audio_packets": state.audio_sent.load(Ordering::Relaxed),
                "dropped_frames": state.frames_dropped.load(Ordering::Relaxed),
                "duration_seconds": state.duration_sec.load(Ordering::Relaxed),
                "position_seconds": state.position_ms.load(Ordering::Relaxed) / 1000,
            })
            .to_string();
            write_json(&mut stream, 200, "OK", &json);
        }
        ("GET", "/api/search") | ("GET", "/api/music/search") | ("GET", "/api/youtube/feed") => {
            let q = parse_query_param(query, "q").unwrap_or_else(|| "__recommend__".to_string());
            match run_ytdlp_search(&q) {
                Ok(results) => {
                    let json = serde_json::json!({
                        "ok": true,
                        "engine": "rust",
                        "results": results,
                    })
                    .to_string();
                    write_json(&mut stream, 200, "OK", &json);
                }
                Err(e) => {
                    let json = serde_json::json!({"ok": false, "error": e}).to_string();
                    write_json(&mut stream, 500, "Error", &json);
                }
            }
        }
        ("POST", "/api/play") => {
            let Ok(req) = serde_json::from_slice::<PlayRequest>(&body_bytes) else {
                write_json(&mut stream, 400, "Bad Request", r#"{"ok":false,"error":"Invalid JSON"}"#);
                return;
            };
            let vid = req.video_id.trim().to_string();
            if vid.len() != 11 {
                write_json(&mut stream, 400, "Bad Request", r#"{"ok":false,"error":"Invalid video_id"}"#);
                return;
            }
            let ip = if req.device_ip.trim().is_empty() || req.device_ip.trim() == "0.0.0.0" {
                state.device_ip.lock().unwrap().clone()
            } else {
                req.device_ip.trim().to_string()
            };
            start_play(&state, vid.clone(), ip, req.start_sec.max(0.0));
            let json = serde_json::json!({
                "ok": true,
                "status": "starting",
                "video_id": vid,
                "engine": "rust",
            })
            .to_string();
            write_json(&mut stream, 202, "Accepted", &json);
        }
        ("POST", "/api/stop") => {
            stop_worker(&state);
            write_json(&mut stream, 200, "OK", r#"{"ok":true,"status":"stopped"}"#);
        }
        ("POST", "/api/pause") | ("POST", "/api/resume") | ("POST", "/api/toggle_pause") => {
            let mut p = state.paused.lock().unwrap();
            *p = match path {
                "/api/pause" => true,
                "/api/resume" => false,
                _ => !*p,
            };
            let paused_now = *p;
            drop(p);
            state.pause_cv.notify_all();
            let json = serde_json::json!({"ok": true, "paused": paused_now}).to_string();
            write_json(&mut stream, 200, "OK", &json);
        }
        ("POST", "/api/seek") => {
            let req = serde_json::from_slice::<SeekRequest>(&body_bytes).unwrap_or(SeekRequest { position_sec: 0.0 });
            let vid = state.video_id.lock().unwrap().clone();
            let ip = state.device_ip.lock().unwrap().clone();
            if vid.is_empty() {
                write_json(&mut stream, 409, "Conflict", r#"{"ok":false,"error":"No active video"}"#);
                return;
            }
            start_play(&state, vid, ip, req.position_sec.max(0.0));
            write_json(&mut stream, 202, "Accepted", r#"{"ok":true,"status":"seeking"}"#);
        }
        ("GET", "/app-debug.apk") | ("GET", "/api/app/update") => {
            let candidates = [
                "android-app/app/build/outputs/apk/debug/app-debug.apk",
                "scripts/youtube_gateway/app-debug.apk",
                "app-debug.apk",
            ];
            let found = candidates.iter().find(|p| PathBuf::from(p).is_file());
            if let Some(p) = found {
                if let Ok(bytes) = fs::read(p) {
                    write_response(&mut stream, 200, "OK", "application/vnd.android.package-archive", &bytes);
                    return;
                }
            }
            write_json(&mut stream, 404, "Not Found", r#"{"ok":false,"error":"APK not found"}"#);
        }
        ("GET", "/") | ("GET", "/index.html") => {
            let candidates = ["scripts/youtube_gateway/index.html", "index.html"];
            if let Some(p) = candidates.iter().find(|p| PathBuf::from(p).is_file()) {
                if let Ok(bytes) = fs::read(p) {
                    write_response(&mut stream, 200, "OK", "text/html; charset=utf-8", &bytes);
                    return;
                }
            }
            write_json(&mut stream, 200, "OK", r#"{"ok":true,"engine":"rust"}"#);
        }
        _ if path.starts_with("/api/") => {
            let esp_ip = state.device_ip.lock().unwrap().clone();
            proxy_to_esp(&mut stream, &esp_ip, method, full_path, &body_bytes);
        }
        _ => {
            write_json(&mut stream, 404, "Not Found", r#"{"ok":false,"error":"Not found"}"#);
        }
    }
}

fn start_discovery_responder(state: Arc<WorkerState>, port: u16) {
    thread::spawn(move || {
        let Ok(sock) = UdpSocket::bind(("0.0.0.0", DISCOVERY_PORT)) else {
            return;
        };
        let _ = sock.set_broadcast(true);
        let mut buf = [0u8; 1024];
        loop {
            if let Ok((len, src)) = sock.recv_from(&mut buf) {
                if buf[..len].windows(DISCOVERY_MAGIC.len()).any(|w| w == DISCOVERY_MAGIC) {
                    let esp_ip = state.device_ip.lock().unwrap().clone();
                    let resp = serde_json::json!({
                        "service": "xiaozhi_gateway",
                        "port": port,
                        "gateway_ip": get_local_lan_ip(),
                        "esp_ip": esp_ip,
                        "ok": true,
                        "engine": "rust",
                    })
                    .to_string();
                    let _ = sock.send_to(resp.as_bytes(), src);
                }
            }
        }
    });
}

fn main() {
    let state = Arc::new(WorkerState::default());
    let port: u16 = 8765;
    start_discovery_responder(Arc::clone(&state), port);

    let addr = format!("0.0.0.0:{}", port);
    let listener = TcpListener::bind(&addr).expect("Failed to bind 0.0.0.0:8765");
    println!("[Rust-Gateway] 100% Pure Rust Server listening on http://{} (UDP discovery on {})", addr, DISCOVERY_PORT);
    for stream in listener.incoming().flatten() {
        let sc = Arc::clone(&state);
        thread::spawn(move || handle_client(stream, sc));
    }
}
