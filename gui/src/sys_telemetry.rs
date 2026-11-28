// SPDX-License-Identifier: GPL-2.0-only

use std::ffi::{CStr, c_char, c_int, c_void};
use std::fs;
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant};

#[derive(Debug, Clone, Default)]
pub struct CpuSysMetrics {
    pub usage_pct: Option<f64>,
    pub freq_avg_mhz: Option<f64>,
    pub freq_max_mhz: Option<f64>,
    pub power_watts: Option<f64>,
}

#[derive(Debug, Clone, Default)]
pub struct GpuSysMetrics {
    pub present: bool,
    pub suspended: bool,
    pub usage_pct: Option<u32>,
    pub clock_mhz: Option<u32>,
    pub mem_clock_mhz: Option<u32>,
    pub power_watts: Option<f64>,
    pub power_limit_watts: Option<f64>,
}

#[derive(Debug, Clone, Default)]
pub struct BatterySysMetrics {
    pub ac_online: Option<bool>,
    pub capacity_pct: Option<u8>,
    pub status: Option<String>,
    pub power_watts: Option<f64>,
    pub voltage_v: Option<f64>,
}

#[derive(Debug, Clone, Default)]
pub struct SystemTelemetry {
    pub cpu: CpuSysMetrics,
    pub gpu: GpuSysMetrics,
    pub nvme_temp_c: Option<f64>,
    pub nvme_peak_temp_c: Option<f64>,
    pub memory_temps_c: Vec<f64>,
    pub wifi_temp_c: Option<f64>,
    pub battery: BatterySysMetrics,
}

// --- Dynamic NVML loader (zero compile-time dependency on proprietary NVIDIA libraries) ---

const RTLD_LAZY: c_int = 0x00001;
const RTLD_LOCAL: c_int = 0x00000;
const NVML_SUCCESS: c_int = 0;
const NVML_CLOCK_GRAPHICS: u32 = 0;
const NVML_CLOCK_MEM: u32 = 2;

unsafe extern "C" {
    fn dlopen(filename: *const c_char, flags: c_int) -> *mut c_void;
    fn dlsym(handle: *mut c_void, symbol: *const c_char) -> *mut c_void;
    fn dlclose(handle: *mut c_void) -> c_int;
}

#[repr(C)]
#[derive(Default)]
struct NvmlUtilization {
    gpu: u32,
    memory: u32,
}

type FnNvmlInit = unsafe extern "C" fn() -> c_int;
type FnNvmlShutdown = unsafe extern "C" fn() -> c_int;
type FnNvmlGetHandle = unsafe extern "C" fn(u32, *mut *mut c_void) -> c_int;
type FnNvmlGetUtil = unsafe extern "C" fn(*mut c_void, *mut NvmlUtilization) -> c_int;
type FnNvmlGetClock = unsafe extern "C" fn(*mut c_void, u32, *mut u32) -> c_int;
type FnNvmlGetPower = unsafe extern "C" fn(*mut c_void, *mut u32) -> c_int;

struct NvmlHandle {
    lib: *mut c_void,
    device: *mut c_void,
    fn_shutdown: FnNvmlShutdown,
    fn_get_util: Option<FnNvmlGetUtil>,
    fn_get_clock: Option<FnNvmlGetClock>,
    fn_get_power: Option<FnNvmlGetPower>,
    fn_get_enforced_limit: Option<FnNvmlGetPower>,
    fn_get_mgmt_limit: Option<FnNvmlGetPower>,
}

impl NvmlHandle {
    fn try_open() -> Option<Self> {
        unsafe {
            let lib = dlopen(c"libnvidia-ml.so.1".as_ptr(), RTLD_LAZY | RTLD_LOCAL);
            if lib.is_null() {
                return None;
            }
            let init_sym = dlsym(lib, c"nvmlInit_v2".as_ptr());
            let shutdown_sym = dlsym(lib, c"nvmlShutdown".as_ptr());
            let handle_sym = dlsym(lib, c"nvmlDeviceGetHandleByIndex_v2".as_ptr());
            if init_sym.is_null() || shutdown_sym.is_null() || handle_sym.is_null() {
                dlclose(lib);
                return None;
            }

            let fn_init: FnNvmlInit = std::mem::transmute(init_sym);
            let fn_shutdown: FnNvmlShutdown = std::mem::transmute(shutdown_sym);
            let fn_get_handle: FnNvmlGetHandle = std::mem::transmute(handle_sym);

            if fn_init() != NVML_SUCCESS {
                dlclose(lib);
                return None;
            }

            let mut device: *mut c_void = std::ptr::null_mut();
            if fn_get_handle(0, &mut device) != NVML_SUCCESS || device.is_null() {
                fn_shutdown();
                dlclose(lib);
                return None;
            }

            let load_opt = |name: &CStr| -> *mut c_void { dlsym(lib, name.as_ptr()) };

            let util_sym = load_opt(c"nvmlDeviceGetUtilizationRates");
            let clock_sym = load_opt(c"nvmlDeviceGetClockInfo");
            let power_sym = load_opt(c"nvmlDeviceGetPowerUsage");
            let enf_sym = load_opt(c"nvmlDeviceGetEnforcedPowerLimit");
            let mgmt_sym = load_opt(c"nvmlDeviceGetPowerManagementLimit");

            Some(Self {
                lib,
                device,
                fn_shutdown,
                fn_get_util: if util_sym.is_null() {
                    None
                } else {
                    Some(std::mem::transmute::<*mut c_void, FnNvmlGetUtil>(util_sym))
                },
                fn_get_clock: if clock_sym.is_null() {
                    None
                } else {
                    Some(std::mem::transmute::<*mut c_void, FnNvmlGetClock>(
                        clock_sym,
                    ))
                },
                fn_get_power: if power_sym.is_null() {
                    None
                } else {
                    Some(std::mem::transmute::<*mut c_void, FnNvmlGetPower>(
                        power_sym,
                    ))
                },
                fn_get_enforced_limit: if enf_sym.is_null() {
                    None
                } else {
                    Some(std::mem::transmute::<*mut c_void, FnNvmlGetPower>(enf_sym))
                },
                fn_get_mgmt_limit: if mgmt_sym.is_null() {
                    None
                } else {
                    Some(std::mem::transmute::<*mut c_void, FnNvmlGetPower>(mgmt_sym))
                },
            })
        }
    }

    fn query(&self) -> GpuSysMetrics {
        let mut m = GpuSysMetrics {
            present: true,
            suspended: false,
            ..Default::default()
        };
        unsafe {
            if let Some(f) = self.fn_get_util {
                let mut u = NvmlUtilization::default();
                if f(self.device, &mut u) == NVML_SUCCESS {
                    m.usage_pct = Some(u.gpu.min(100));
                }
            }
            if let Some(f) = self.fn_get_clock {
                let mut clk = 0u32;
                if f(self.device, NVML_CLOCK_GRAPHICS, &mut clk) == NVML_SUCCESS {
                    m.clock_mhz = Some(clk);
                }
                let mut mem_clk = 0u32;
                if f(self.device, NVML_CLOCK_MEM, &mut mem_clk) == NVML_SUCCESS && mem_clk > 0 {
                    m.mem_clock_mhz = Some(mem_clk);
                }
            }
            if let Some(f) = self.fn_get_power {
                let mut mw = 0u32;
                if f(self.device, &mut mw) == NVML_SUCCESS {
                    m.power_watts = Some(f64::from(mw) / 1000.0);
                }
            }
            let mut lim_mw = 0u32;
            let got_limit = self
                .fn_get_enforced_limit
                .is_some_and(|f| f(self.device, &mut lim_mw) == NVML_SUCCESS)
                || self
                    .fn_get_mgmt_limit
                    .is_some_and(|f| f(self.device, &mut lim_mw) == NVML_SUCCESS);
            if got_limit && lim_mw > 0 {
                m.power_limit_watts = Some(f64::from(lim_mw) / 1000.0);
            }
        }
        m
    }
}

impl Drop for NvmlHandle {
    fn drop(&mut self) {
        unsafe {
            (self.fn_shutdown)();
            dlclose(self.lib);
        }
    }
}

// --- Main System Telemetry Sampler ---

pub struct SystemTelemetrySampler {
    last_sample_at: Option<Instant>,
    cached: SystemTelemetry,

    // CPU stat delta state
    prev_cpu_stat: Option<(u64, u64)>,
    freq_paths: Vec<PathBuf>,

    // Intel RAPL energy delta state
    rapl_energy_path: Option<PathBuf>,
    rapl_max_range_uj: Option<u64>,
    prev_rapl: Option<(u64, Instant)>,

    // NVIDIA GPU (DRM RTD3 guard + lazy NVML)
    nvidia_runtime_status_path: Option<PathBuf>,
    nvml: Option<NvmlHandle>,
    nvml_tried_failed: bool,

    // Board hwmon paths
    nvme_temp_paths: Vec<PathBuf>,
    memory_temp_paths: Vec<PathBuf>,
    wifi_temp_path: Option<PathBuf>,

    // Power supply paths
    ac_online_path: Option<PathBuf>,
    bat_dir: Option<PathBuf>,
}

impl SystemTelemetrySampler {
    pub fn new() -> Self {
        let freq_paths = discover_cpu_freq_paths();
        let (rapl_energy_path, rapl_max_range_uj) = discover_rapl_package();
        let nvidia_runtime_status_path = discover_nvidia_runtime_status();
        let (nvme_temp_paths, memory_temp_paths, wifi_temp_path) = discover_board_hwmon();
        let (ac_online_path, bat_dir) = discover_power_supplies();

        let prev_cpu_stat = read_proc_stat_totals();
        let prev_rapl = rapl_energy_path
            .as_deref()
            .and_then(read_u64)
            .map(|uj| (uj, Instant::now()));

        Self {
            last_sample_at: None,
            cached: SystemTelemetry::default(),
            prev_cpu_stat,
            freq_paths,
            rapl_energy_path,
            rapl_max_range_uj,
            prev_rapl,
            nvidia_runtime_status_path,
            nvml: None,
            nvml_tried_failed: false,
            nvme_temp_paths,
            memory_temp_paths,
            wifi_temp_path,
            ac_online_path,
            bat_dir,
        }
    }

    /// Samples host system telemetry, reusing the previous snapshot if called within 250 ms
    /// so bursty UI/D-Bus refreshes do not skew `/proc/stat` or RAPL delta windows.
    pub fn sample(&mut self) -> SystemTelemetry {
        let now = Instant::now();
        if let Some(last) = self.last_sample_at
            && now.duration_since(last) < Duration::from_millis(250)
        {
            return self.cached.clone();
        }
        self.last_sample_at = Some(now);

        let mut out = self.cached.clone();

        // 1. CPU usage (/proc/stat)
        if let Some((total, idle)) = read_proc_stat_totals() {
            if let Some((prev_total, prev_idle)) = self.prev_cpu_stat
                && let Some(pct) = compute_cpu_usage_pct(prev_total, prev_idle, total, idle)
            {
                out.cpu.usage_pct = Some(pct);
            }
            self.prev_cpu_stat = Some((total, idle));
        }

        // 2. CPU clock speed (cpufreq scaling_cur_freq)
        let (avg_mhz, max_mhz) = read_cpu_freqs_mhz(&self.freq_paths);
        out.cpu.freq_avg_mhz = avg_mhz;
        out.cpu.freq_max_mhz = max_mhz;

        // 3. CPU package power (Intel RAPL energy_uj)
        if let Some(ref path) = self.rapl_energy_path
            && let Some(now_uj) = read_u64(path)
        {
            if let Some((prev_uj, prev_t)) = self.prev_rapl {
                let dt = now.duration_since(prev_t).as_secs_f64();
                if dt >= 0.05 {
                    if let Some(w) = compute_rapl_watts(prev_uj, now_uj, self.rapl_max_range_uj, dt)
                    {
                        out.cpu.power_watts = Some(w);
                    }
                    self.prev_rapl = Some((now_uj, now));
                }
            } else {
                self.prev_rapl = Some((now_uj, now));
            }
        }

        // 4. Discrete NVIDIA GPU (guarded by PCI runtime_status so suspended D3cold is never woken)
        out.gpu = self.sample_gpu();

        // 5. NVMe SSD temps (composite = temp1_input, peak = max across all nvme temp*_input)
        out.nvme_temp_c = self
            .nvme_temp_paths
            .first()
            .and_then(|p| read_millic_temp(p));
        out.nvme_peak_temp_c = self
            .nvme_temp_paths
            .iter()
            .filter_map(|p| read_millic_temp(p))
            .reduce(f64::max);

        // 6. DDR5 SO-DIMM temps (spd5118)
        out.memory_temps_c = self
            .memory_temp_paths
            .iter()
            .filter_map(|p| read_millic_temp(p))
            .collect();

        // 7. Wi-Fi NIC temp (iwlwifi)
        out.wifi_temp_c = self.wifi_temp_path.as_deref().and_then(read_millic_temp);

        // 8. AC & Battery state
        out.battery = self.sample_battery();

        self.cached = out.clone();
        out
    }

    fn sample_gpu(&mut self) -> GpuSysMetrics {
        if let Some(ref rt_path) = self.nvidia_runtime_status_path {
            let status = fs::read_to_string(rt_path).unwrap_or_default();
            let trimmed = status.trim();
            if trimmed == "suspended" || trimmed == "suspending" {
                // Drop NVML if held so we do not interfere with D3cold power gating.
                self.nvml = None;
                return GpuSysMetrics {
                    present: true,
                    suspended: true,
                    ..Default::default()
                };
            }
        }

        if self.nvml.is_none() && !self.nvml_tried_failed {
            match NvmlHandle::try_open() {
                Some(h) => self.nvml = Some(h),
                None => self.nvml_tried_failed = true,
            }
        }

        if let Some(ref nvml) = self.nvml {
            return nvml.query();
        }

        GpuSysMetrics {
            present: self.nvidia_runtime_status_path.is_some(),
            suspended: false,
            ..Default::default()
        }
    }

    fn sample_battery(&self) -> BatterySysMetrics {
        let mut b = BatterySysMetrics {
            ac_online: self
                .ac_online_path
                .as_deref()
                .and_then(read_u64)
                .map(|v| v != 0),
            ..Default::default()
        };

        if let Some(ref dir) = self.bat_dir {
            b.capacity_pct = read_u64(&dir.join("capacity")).map(|v| v.min(100) as u8);
            b.status = fs::read_to_string(dir.join("status"))
                .ok()
                .map(|s| s.trim().to_string())
                .filter(|s| !s.is_empty());
            b.voltage_v = read_u64(&dir.join("voltage_now")).map(|uv| uv as f64 / 1_000_000.0);

            if let Some(uw) = read_i64(&dir.join("power_now")) {
                b.power_watts = Some((uw.unsigned_abs() as f64) / 1_000_000.0);
            } else if let (Some(ua), Some(v)) = (read_i64(&dir.join("current_now")), b.voltage_v) {
                b.power_watts = Some((ua.unsigned_abs() as f64 / 1_000_000.0) * v);
            }
        }

        b
    }
}

// --- Pure helper functions & discovery ---

fn read_u64(path: &Path) -> Option<u64> {
    fs::read_to_string(path).ok()?.trim().parse::<u64>().ok()
}

fn read_i64(path: &Path) -> Option<i64> {
    fs::read_to_string(path).ok()?.trim().parse::<i64>().ok()
}

fn read_millic_temp(path: &Path) -> Option<f64> {
    let mc = read_i64(path)?;
    if !(-40_000..=150_000).contains(&mc) {
        return None;
    }
    Some(mc as f64 / 1000.0)
}

fn parse_proc_stat_line(line: &str) -> Option<(u64, u64)> {
    let mut parts = line.split_whitespace();
    if parts.next()? != "cpu" {
        return None;
    }
    let vals: Vec<u64> = parts
        .take(8)
        .filter_map(|p| p.parse::<u64>().ok())
        .collect();
    if vals.len() < 4 {
        return None;
    }
    let idle = vals[3].saturating_add(vals.get(4).copied().unwrap_or(0));
    let total: u64 = vals.iter().copied().sum();
    Some((total, idle))
}

fn read_proc_stat_totals() -> Option<(u64, u64)> {
    let content = fs::read_to_string("/proc/stat").ok()?;
    let first = content.lines().next()?;
    parse_proc_stat_line(first)
}

fn compute_cpu_usage_pct(prev_total: u64, prev_idle: u64, total: u64, idle: u64) -> Option<f64> {
    let dt = total.checked_sub(prev_total)?;
    if dt == 0 {
        return None;
    }
    let di = idle.saturating_sub(prev_idle).min(dt);
    let busy = dt.saturating_sub(di);
    Some(((busy as f64 / dt as f64) * 100.0).clamp(0.0, 100.0))
}

fn compute_rapl_watts(
    prev_uj: u64,
    now_uj: u64,
    max_range_uj: Option<u64>,
    dt_secs: f64,
) -> Option<f64> {
    if dt_secs <= 0.0 {
        return None;
    }
    let delta_uj = if now_uj >= prev_uj {
        now_uj - prev_uj
    } else if let Some(max_range) = max_range_uj
        && max_range > prev_uj
    {
        (max_range - prev_uj).saturating_add(now_uj)
    } else {
        return None;
    };
    let watts = (delta_uj as f64) / (dt_secs * 1_000_000.0);
    if (0.0..=300.0).contains(&watts) {
        Some(watts)
    } else {
        None
    }
}

fn discover_cpu_freq_paths() -> Vec<PathBuf> {
    let mut paths = Vec::new();
    let Ok(entries) = fs::read_dir("/sys/devices/system/cpu") else {
        return paths;
    };
    for entry in entries.flatten() {
        let name = entry.file_name();
        let Some(s) = name.to_str() else { continue };
        if let Some(rest) = s.strip_prefix("cpu")
            && !rest.is_empty()
            && rest.bytes().all(|b| b.is_ascii_digit())
        {
            let p = entry.path().join("cpufreq/scaling_cur_freq");
            if p.is_file() {
                paths.push(p);
            }
        }
    }
    paths.sort();
    paths
}

fn read_cpu_freqs_mhz(paths: &[PathBuf]) -> (Option<f64>, Option<f64>) {
    let mut sum_khz = 0.0f64;
    let mut max_khz = 0.0f64;
    let mut count = 0usize;
    for p in paths {
        if let Some(khz) = read_u64(p)
            && khz > 0
        {
            let kf = khz as f64;
            sum_khz += kf;
            if kf > max_khz {
                max_khz = kf;
            }
            count += 1;
        }
    }
    if count == 0 {
        (None, None)
    } else {
        (
            Some(sum_khz / (count as f64) / 1000.0),
            Some(max_khz / 1000.0),
        )
    }
}

fn discover_rapl_package() -> (Option<PathBuf>, Option<u64>) {
    let candidates = [
        "/sys/class/powercap/intel-rapl:0",
        "/sys/class/powercap/intel-rapl-mmio:0",
    ];
    for dir in candidates {
        let energy = Path::new(dir).join("energy_uj");
        if read_u64(&energy).is_some() {
            let max_range = read_u64(&Path::new(dir).join("max_energy_range_uj"));
            return (Some(energy), max_range);
        }
    }
    (None, None)
}

fn discover_nvidia_runtime_status() -> Option<PathBuf> {
    let entries = fs::read_dir("/sys/class/drm").ok()?;
    for entry in entries.flatten() {
        let name = entry.file_name();
        let Some(s) = name.to_str() else { continue };
        if !s.starts_with("card") || s.contains('-') {
            continue;
        }
        let dev = entry.path().join("device");
        let vendor = fs::read_to_string(dev.join("vendor")).unwrap_or_default();
        if vendor.trim().eq_ignore_ascii_case("0x10de") {
            let rt = dev.join("power/runtime_status");
            if rt.is_file() {
                return Some(rt);
            }
        }
    }
    None
}

fn discover_board_hwmon() -> (Vec<PathBuf>, Vec<PathBuf>, Option<PathBuf>) {
    let mut nvme = Vec::new();
    let mut mem = Vec::new();
    let mut wifi = None;

    let Ok(entries) = fs::read_dir("/sys/class/hwmon") else {
        return (nvme, mem, wifi);
    };
    let mut dirs: Vec<PathBuf> = entries.flatten().map(|e| e.path()).collect();
    dirs.sort();

    for dir in dirs {
        let Ok(raw_name) = fs::read_to_string(dir.join("name")) else {
            continue;
        };
        let name = raw_name.trim();
        if name == "nvme" && nvme.is_empty() {
            for idx in 1..=8 {
                let p = dir.join(format!("temp{idx}_input"));
                if p.is_file() {
                    nvme.push(p);
                }
            }
        } else if name == "spd5118" || name == "jc42" {
            let p = dir.join("temp1_input");
            if p.is_file() {
                mem.push(p);
            }
        } else if name.starts_with("iwlwifi") && wifi.is_none() {
            let p = dir.join("temp1_input");
            if p.is_file() {
                wifi = Some(p);
            }
        }
    }

    (nvme, mem, wifi)
}

fn discover_power_supplies() -> (Option<PathBuf>, Option<PathBuf>) {
    let mut ac_online = None;
    let mut bat_dir = None;

    let Ok(entries) = fs::read_dir("/sys/class/power_supply") else {
        return (ac_online, bat_dir);
    };
    let mut dirs: Vec<PathBuf> = entries.flatten().map(|e| e.path()).collect();
    dirs.sort();

    for dir in dirs {
        let Ok(raw_type) = fs::read_to_string(dir.join("type")) else {
            continue;
        };
        match raw_type.trim() {
            "Mains" if ac_online.is_none() => {
                let p = dir.join("online");
                if p.is_file() {
                    ac_online = Some(p);
                }
            }
            "Battery" if bat_dir.is_none() => {
                bat_dir = Some(dir);
            }
            _ => {}
        }
    }

    (ac_online, bat_dir)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parse_proc_stat_and_compute_usage() {
        let (t1, i1) =
            parse_proc_stat_line("cpu  1000 0 200 8000 800 0 0 0 0 0").expect("valid line");
        assert_eq!(t1, 10_000);
        assert_eq!(i1, 8_800);

        let (t2, i2) =
            parse_proc_stat_line("cpu  1250 0 250 8600 900 0 0 0 0 0").expect("valid line");
        // dt = 1000, di = 700, busy = 300 -> 30.0%
        let pct = compute_cpu_usage_pct(t1, i1, t2, i2).unwrap();
        assert!((pct - 30.0).abs() < 1e-6);
    }

    #[test]
    fn rapl_delta_handles_counter_wraparound() {
        let max_range = 100_000_000u64;
        // Normal increment: 25_000_000 uJ over 1.0 s = 25.0 W
        let w1 = compute_rapl_watts(10_000_000, 35_000_000, Some(max_range), 1.0).unwrap();
        assert!((w1 - 25.0).abs() < 1e-6);

        // Wraparound: 90M -> 10M with max_range 100M = 20M uJ over 0.5 s = 40.0 W
        let w2 = compute_rapl_watts(90_000_000, 10_000_000, Some(max_range), 0.5).unwrap();
        assert!((w2 - 40.0).abs() < 1e-6);
    }

    #[test]
    fn live_sampler_runs_without_panicking() {
        let mut s = SystemTelemetrySampler::new();
        let snap = s.sample();
        // Frequency should be present on any Linux host with cpufreq
        if let Some(mhz) = snap.cpu.freq_avg_mhz {
            assert!(mhz > 100.0 && mhz < 10_000.0);
        }
    }
}
