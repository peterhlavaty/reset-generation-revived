//! Running and driving the built desktop game (Windows): `run`, `lan-test`, `keys`, `shot`,
//! `killgame`. Logs go to build/logs, screenshots to build/shots.

use crate::util::{root, R};
use std::path::PathBuf;
use std::process::{Command, Stdio};
use std::time::{Duration, Instant};

/// The game's processes (also the retired Java build's).
const GAME_EXES: [&str; 2] = ["ResetGeneration.exe", "ResetGeneration-Revived.exe"];

fn exe() -> PathBuf {
    let dist = format!("ResetGeneration-Revived-{}", std::env::consts::OS);
    root().join("dist").join(dist).join(format!("ResetGeneration{}", std::env::consts::EXE_SUFFIX))
}

fn logs() -> PathBuf {
    let d = root().join("build/logs");
    let _ = std::fs::create_dir_all(&d);
    d
}

/// Starts the game with its log in build/logs/<log>.
fn spawn(args: &[String], log: &str) -> R<u32> {
    if !exe().exists() {
        return Err("build first: cargo x build-desktop".into());
    }
    let path = logs().join(log);
    let _ = std::fs::remove_file(&path);
    crate::util::no_inherit();
    let child = Command::new(exe())
        .args(args)
        .arg(format!("--log={}", path.display()))
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .spawn()?;
    Ok(child.id())
}

/// Starts the game (arguments as on its command line, e.g. --nickname=Bob --server=lan;
/// `--log=NAME.log`: its log in build/logs, default run.log, so several games can run at once).
pub fn run(args: &[String]) -> R<()> {
    if args.iter().any(|a| a == "--help" || a == "-h") {
        println!("cargo x run [game options: --server=auto|lan|online|URL --nickname=N --host=auto --host_players=N
                    --host_password=X --window_scale=N --window_x=X --window_y=Y --keys=MS:KEY,...] [--log=NAME.log]");
        return Ok(());
    }
    let log = args.iter().find_map(|a| a.strip_prefix("--log=")).unwrap_or("run.log").to_string();
    let rest: Vec<String> = args.iter().filter(|a| !a.starts_with("--log=")).cloned().collect();
    let pid = spawn(&rest, &log)?;
    println!("started pid {pid}, log {}", logs().join(&log).display());
    Ok(())
}

pub fn killgame() -> R<()> {
    for im in GAME_EXES.iter().copied().chain(["rg-relay.exe"]) {
        let _ = Command::new("taskkill").args(["/IM", im, "/F"]).stdout(Stdio::null()).stderr(Stdio::null()).status();
    }
    Ok(())
}

/// Several games on this PC: one hosts a match for N players, the others join it with Quick
/// Match (menus driven by --keys; the relay seats them in the game from their own network), then
/// the host starts it (Enter on its start panel). `--server=X` picks the relay (default auto).
pub fn lan_test(args: &[String]) -> R<()> {
    let mut n = 2;
    let mut server = "auto".to_string();
    let mut password = String::new();
    for a in args {
        if let Some(s) = a.strip_prefix("--server=") {
            server = s.to_string();
        } else if let Some(p) = a.strip_prefix("--password=") {
            // the game's password: 6 to 12 letters and digits (the relay's rule), typed by the joiners
            password = p.to_ascii_uppercase();
            if !(6..=12).contains(&password.len()) || !password.bytes().all(|b| b.is_ascii_alphanumeric()) {
                return Err("--password=X: 6 to 12 letters and digits".into());
            }
        } else if let Ok(v) = a.parse::<usize>() {
            n = v.clamp(2, 4);
        }
    }
    killgame()?;
    let s = format!("--server={server}");
    let host_log = logs().join("host.log");
    let host = spawn(
        &[
            "--nickname=Host".into(),
            s.clone(),
            "--host=auto".into(),
            "--host_hero=RANDOM".into(),
            format!("--host_players={n}"),
            format!("--host_password={password}"),
            "--keys=6000:ESC".into(),
            "--window_scale=1".into(),
            "--window_x=20".into(),
            "--window_y=20".into(),
        ],
        "host.log",
    )?;
    // the others start once the host is hosting
    let t = Instant::now();
    while !std::fs::read_to_string(&host_log).unwrap_or_default().contains("host: hosting") {
        if t.elapsed() > Duration::from_secs(90) {
            return Err(format!("the host did not start hosting, see {}", host_log.display()).into());
        }
        std::thread::sleep(Duration::from_millis(500));
    }
    // with a password: the game is offered once the relay said it keeps passwords
    while !password.is_empty() {
        let log = std::fs::read_to_string(&host_log).unwrap_or_default();
        if log.contains("cannot keep a password") {
            return Err(format!("the relay cannot keep a password (an older one), see {}", host_log.display()).into());
        }
        if log.contains("host: offering room") {
            if !log.contains("player(s), with a password") {
                return Err(format!("the host offered its game without its password, see {}", host_log.display()).into());
            }
            break;
        }
        if t.elapsed() > Duration::from_secs(90) {
            return Err(format!("the host did not offer its game, see {}", host_log.display()).into());
        }
        std::thread::sleep(Duration::from_millis(500));
    }
    // intro, main menu (ESC opens Quit -> No), down to Quick Match, pick the first hero; with a
    // password: OK on the game (the list's only one) asks for it, type it, OK
    let mut joiners = Vec::new();
    let mut keys = "--keys=6000:ESC,8000:ESC,9500:RETURN,10500:DOWN,11000:DOWN,11500:RETURN,14500:RETURN".to_string();
    if !password.is_empty() {
        keys += &format!(",17000:RETURN,17500:TEXT={password},18500:RETURN");
    }
    // (typed as characters: keys would type what this PC's keyboard layout makes of them)
    let retry = if password.is_empty() { "RETURN".to_string() } else { format!("RETURN,WAIT300,TEXT={password},WAIT300,RETURN") };
    for i in 2..=n {
        joiners.push(spawn(
            &[
                format!("--nickname=Player{i}"),
                s.clone(),
                keys.clone(),
                "--window_scale=1".into(),
                format!("--window_x={}", (i - 1) % 2 * 680 + 20),
                format!("--window_y={}", (i - 1) / 2 * 420 + 20),
            ],
            &format!("player{i}.log"),
        )?);
        std::thread::sleep(Duration::from_secs(2));
    }
    // the host starts the game once everybody sat down
    let seated = format!("host: {m} of {m} player(s) seated", m = n - 1);
    let t = Instant::now();
    while !std::fs::read_to_string(&host_log).unwrap_or_default().contains(&seated) {
        // a slow start (login, a busy PC) can make the hero screen come after the last key: Enter
        // again once every joiner's keys are done
        let s = t.elapsed().as_secs();
        let first = if password.is_empty() { 16 } else { 20 };
        if s >= first && s % 4 == 2 {
            for &p in &joiners {
                let _ = win::find(Some(p)).and_then(|w| win::send_keys(w, &retry));
            }
            std::thread::sleep(Duration::from_secs(1));
        }
        if t.elapsed() > Duration::from_secs(90) {
            return Err(format!("the players did not sit down, see {}", logs().display()).into());
        }
        std::thread::sleep(Duration::from_millis(500));
    }
    std::thread::sleep(Duration::from_secs(1));
    match win::find(Some(host)).and_then(|w| win::send_keys(w, "RETURN")) {
        Ok(()) => println!("started {n} games, the host started the match (logs: {})", logs().display()),
        Err(e) => println!("started {n} games (logs: {}); press Enter in the host's window to start ({e})", logs().display()),
    }
    Ok(())
}

/// `keys "RETURN,DOWN,WAIT500" [shot-name] [--pid=N]`: key presses to the game window, then a
/// screenshot (build/shots/<name>.png).
pub fn keys(args: &[String]) -> R<()> {
    let (pid, rest) = pid_arg(args);
    let keys = rest.first().cloned().unwrap_or_default();
    let w = win::find(pid)?;
    win::send_keys(w, &keys)?;
    if let Some(name) = rest.get(1) {
        shot_to(w, name)?;
    }
    Ok(())
}

pub fn shot(args: &[String]) -> R<()> {
    let (pid, rest) = pid_arg(args);
    let w = win::find(pid)?;
    shot_to(w, rest.first().map(String::as_str).unwrap_or("shot"))
}

fn pid_arg(args: &[String]) -> (Option<u32>, Vec<String>) {
    let pid = args.iter().find_map(|a| a.strip_prefix("--pid=")?.parse().ok());
    (pid, args.iter().filter(|a| !a.starts_with("--pid=")).cloned().collect())
}

fn shot_to(w: win::Window, name: &str) -> R<()> {
    let (width, height, rgba) = win::capture(w)?;
    let d = root().join("build/shots");
    std::fs::create_dir_all(&d)?;
    let p = d.join(format!("{name}.png"));
    let mut enc = png::Encoder::new(std::io::BufWriter::new(std::fs::File::create(&p)?), width, height);
    enc.set_color(png::ColorType::Rgba);
    enc.write_header()?.write_image_data(&rgba)?;
    println!("{} ({width}x{height}): {}", p.display(), win::title(w));
    Ok(())
}

#[cfg(not(windows))]
mod win {
    use crate::util::R;
    #[derive(Clone, Copy)]
    pub struct Window;
    pub fn find(_: Option<u32>) -> R<Window> {
        Err("only on Windows".into())
    }
    pub fn send_keys(_: Window, _: &str) -> R<()> {
        Err("only on Windows".into())
    }
    pub fn capture(_: Window) -> R<(u32, u32, Vec<u8>)> {
        Err("only on Windows".into())
    }
    pub fn title(_: Window) -> String {
        String::new()
    }
}

#[cfg(windows)]
mod win {
    use crate::util::R;
    use std::time::Duration;
    use windows_sys::Win32::Foundation::{CloseHandle, HWND, LPARAM, RECT};
    use windows_sys::Win32::Graphics::Gdi::*;
    use windows_sys::Win32::Storage::Xps::{PrintWindow, PRINT_WINDOW_FLAGS};
    use windows_sys::Win32::System::Diagnostics::ToolHelp::*;
    use windows_sys::Win32::UI::Input::KeyboardAndMouse::MapVirtualKeyW;
    use windows_sys::Win32::UI::WindowsAndMessaging::*;

    #[derive(Clone, Copy)]
    pub struct Window(HWND);

    fn game_pids() -> Vec<u32> {
        let mut out = Vec::new();
        unsafe {
            let snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            let mut e: PROCESSENTRY32W = std::mem::zeroed();
            e.dwSize = std::mem::size_of::<PROCESSENTRY32W>() as u32;
            let mut ok = Process32FirstW(snap, &mut e) != 0;
            while ok {
                let n = String::from_utf16_lossy(&e.szExeFile[..e.szExeFile.iter().position(|&c| c == 0).unwrap_or(260)]);
                if super::GAME_EXES.iter().any(|e| n.eq_ignore_ascii_case(e)) {
                    out.push(e.th32ProcessID);
                }
                ok = Process32NextW(snap, &mut e) != 0;
            }
            CloseHandle(snap);
        }
        out.sort();
        out
    }

    pub fn title(w: Window) -> String {
        let mut buf = [0u16; 256];
        let n = unsafe { GetWindowTextW(w.0, buf.as_mut_ptr(), 256) };
        String::from_utf16_lossy(&buf[..n.max(0) as usize])
    }

    /// The game's main window (of process `pid`, or of the first game process that has one; the
    /// launcher exe also runs as a process without a window).
    pub fn find(pid: Option<u32>) -> R<Window> {
        let pids = game_pids();
        if pids.is_empty() {
            return Err("the game is not running".into());
        }
        let want: Vec<u32> = pid.map(|p| vec![p]).unwrap_or_else(|| pids.clone());
        struct Search(Vec<u32>, HWND);
        unsafe extern "system" fn cb(h: HWND, l: LPARAM) -> i32 {
            let s = &mut *(l as *mut Search);
            let mut p = 0u32;
            GetWindowThreadProcessId(h, &mut p);
            if s.0.contains(&p) && IsWindowVisible(h) != 0 && GetWindowTextLengthW(h) > 0 {
                s.1 = h;
                return 0;
            }
            1
        }
        let mut s = Search(want, std::ptr::null_mut());
        unsafe {
            SetProcessDPIAware();
            EnumWindows(Some(cb), &mut s as *mut Search as LPARAM);
        }
        if s.1.is_null() {
            return Err(format!("no game window (game processes: {pids:?})").into());
        }
        Ok(Window(s.1))
    }

    fn vk(k: &str) -> R<u8> {
        Ok(match k {
            "RETURN" | "ENTER" => 0x0d,
            "ESC" | "ESCAPE" => 0x1b,
            "SPACE" => 0x20,
            "LEFT" => 0x25,
            "UP" => 0x26,
            "RIGHT" => 0x27,
            "DOWN" => 0x28,
            "BACK" => 0x08,
            "TAB" => 0x09,
            "SHIFT" => 0x10,
            "CTRL" => 0x11,
            "ALT" => 0x12,
            "CTRLR" => 0xa3,
            "F1" => 0x70,
            "F2" => 0x71,
            "F5" => 0x74,
            "F11" => 0x7a,
            k if k.len() == 1 => k.as_bytes()[0].to_ascii_uppercase(),
            k => u8::from_str_radix(k, 16).map_err(|_| format!("unknown key {k}"))?,
        })
    }

    /// RETURN,DOWN,WAIT500,TEXT=abc,…: each key held 80 ms, 300 ms apart, posted to that window:
    /// it need not have the focus, and no other window gets them (with several games open, or the
    /// user typing elsewhere). TEXT= types its characters (WM_CHAR, no key: a key would type
    /// what this PC's keyboard layout makes of it, e.g. a Slovak one's digit row gives accents).
    pub fn send_keys(w: Window, keys: &str) -> R<()> {
        for raw in keys.split(',').map(str::trim).filter(|k| !k.is_empty()) {
            if raw.len() > 5 && raw[..5].eq_ignore_ascii_case("TEXT=") {
                for ch in raw[5..].chars() {
                    unsafe { PostMessageW(w.0, WM_CHAR, ch as usize, 1) };
                    std::thread::sleep(Duration::from_millis(60));
                }
                std::thread::sleep(Duration::from_millis(300));
                continue;
            }
            let k = raw.to_ascii_uppercase();
            if let Some(ms) = k.strip_prefix("WAIT") {
                std::thread::sleep(Duration::from_millis(ms.parse().unwrap_or(500)));
                continue;
            }
            let code = vk(&k)?;
            unsafe {
                // lParam: repeat 1, scan code, extended key (the arrows and their block)
                let sc = MapVirtualKeyW(code as u32, 0) as isize;
                let l = 1 | sc << 16 | if (0x21..=0x2e).contains(&code) { 1 << 24 } else { 0 };
                PostMessageW(w.0, WM_KEYDOWN, code as usize, l);
                std::thread::sleep(Duration::from_millis(80));
                PostMessageW(w.0, WM_KEYUP, code as usize, l | 3 << 30);
            }
            std::thread::sleep(Duration::from_millis(300));
        }
        Ok(())
    }

    /// The client area as RGBA (PrintWindow: works when other windows overlap it).
    pub fn capture(w: Window) -> R<(u32, u32, Vec<u8>)> {
        unsafe {
            let (mut wr, mut cr): (RECT, RECT) = (std::mem::zeroed(), std::mem::zeroed());
            GetWindowRect(w.0, &mut wr);
            GetClientRect(w.0, &mut cr);
            let mut pt = windows_sys::Win32::Foundation::POINT { x: 0, y: 0 };
            ClientToScreen(w.0, &mut pt);
            let (fw, fh) = (wr.right - wr.left, wr.bottom - wr.top);
            let (cw, ch) = (cr.right - cr.left, cr.bottom - cr.top);
            if cw <= 0 || ch <= 0 {
                return Err("the window has no client area (minimised?)".into());
            }
            let screen = GetDC(std::ptr::null_mut());
            let dc = CreateCompatibleDC(screen);
            let bmp = CreateCompatibleBitmap(screen, fw, fh);
            let old = SelectObject(dc, bmp);
            PrintWindow(w.0, dc, 2 as PRINT_WINDOW_FLAGS); // PW_RENDERFULLCONTENT
            let mut info: BITMAPINFO = std::mem::zeroed();
            info.bmiHeader.biSize = std::mem::size_of::<BITMAPINFOHEADER>() as u32;
            info.bmiHeader.biWidth = fw;
            info.bmiHeader.biHeight = -fh; // top-down
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            let mut px = vec![0u8; (fw * fh * 4) as usize];
            SelectObject(dc, old);
            GetDIBits(dc, bmp, 0, fh as u32, px.as_mut_ptr().cast(), &mut info, DIB_RGB_COLORS);
            DeleteObject(bmp);
            DeleteDC(dc);
            ReleaseDC(std::ptr::null_mut(), screen);
            let (ox, oy) = (pt.x - wr.left, pt.y - wr.top);
            let mut out = Vec::with_capacity((cw * ch * 4) as usize);
            for y in 0..ch {
                for x in 0..cw {
                    let i = (((oy + y) * fw + ox + x) * 4) as usize;
                    out.extend_from_slice(&[px[i + 2], px[i + 1], px[i], 255]);
                }
            }
            Ok((cw as u32, ch as u32, out))
        }
    }
}
