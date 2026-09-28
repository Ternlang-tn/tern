// The on-disk log of one queue: the same files and formats as ternq (see
// examples/queue/broker/log.tn).
use bytes::Bytes;
use std::collections::HashSet;
use std::fs::{self, File, OpenOptions};
use std::io::Write;
use std::os::unix::io::AsRawFd;
use std::sync::Arc;

extern "C" {
    fn fdatasync(fd: libc::c_int) -> libc::c_int;
}

pub fn fatal(msg: &str) -> ! {
    println!("rustq: fatal: {msg}");
    std::process::exit(1)
}

// fdatasync, or F_FULLFSYNC on macOS when full is set (as ternq does)
pub fn sync_file(f: &File, full: bool) -> bool {
    let fd = f.as_raw_fd();
    unsafe {
        #[cfg(target_os = "macos")]
        if full {
            return libc::fcntl(fd, libc::F_FULLFSYNC) == 0;
        }
        let _ = full;
        fdatasync(fd) == 0
    }
}

fn fsync_dir(dir: &str) {
    if let Ok(d) = File::open(dir) {
        let _ = d.sync_all();
    }
}

pub fn seg_path(dir: &str, base: i64) -> String {
    format!("{dir}/{base:020}.log")
}

fn open_append(path: &str) -> File {
    OpenOptions::new().create(true).append(true).open(path).unwrap_or_else(|_| fatal(&format!("can't open {path}")))
}

pub fn write_all(mut f: &File, b: &[u8]) {
    if !b.is_empty() && f.write_all(b).is_err() {
        fatal("write to the log failed");
    }
}

pub struct Log {
    pub dir: String,
    pub seg: Arc<File>,
    pub seg_size: i64,
    pub segs: Vec<i64>,
    pub ack: Arc<File>,
    pub ack_size: i64,
}

impl Log {
    pub fn open(dir: &str, segs: Vec<i64>, end: i64, last_size: i64) -> Log {
        let _ = fs::create_dir_all(dir);
        let (segs, base, size) = if segs.is_empty() { (vec![end], end, 0) } else { let b = *segs.last().unwrap(); (segs, b, last_size) };
        let seg = Arc::new(open_append(&seg_path(dir, base)));
        let ack = Arc::new(open_append(&format!("{dir}/acks.log")));
        fsync_dir(dir);
        Log { dir: dir.to_string(), seg, seg_size: size, segs, ack, ack_size: 0 }
    }
    pub fn roll(&mut self, base: i64) {
        self.seg = Arc::new(open_append(&seg_path(&self.dir, base)));
        self.seg_size = 0;
        self.segs.push(base);
        fsync_dir(&self.dir);
    }
    pub fn drop_segments(&mut self, low: i64) {
        let mut k = 0;
        while k + 1 < self.segs.len() && self.segs[k + 1] <= low {
            let _ = fs::remove_file(seg_path(&self.dir, self.segs[k]));
            k += 1;
        }
        self.segs.drain(..k);
    }
    pub fn checkpoint(&mut self, text: &[u8], full: bool) {
        let tmp = format!("{}/groups.ckpt.tmp", self.dir);
        let mut f = File::create(&tmp).unwrap_or_else(|_| fatal("can't write the checkpoint"));
        let _ = f.write_all(text);
        sync_file(&f, full);
        drop(f);
        let _ = fs::rename(&tmp, format!("{}/groups.ckpt", self.dir));
        let _ = fs::write(format!("{}/acks.log", self.dir), b"");
        self.ack = Arc::new(open_append(&format!("{}/acks.log", self.dir)));
        self.ack_size = 0;
        fsync_dir(&self.dir);
    }
}

pub fn read_int(s: &[u8], pos: &mut usize) -> i64 {
    let mut p = *pos;
    while p < s.len() && s[p] == b' ' {
        p += 1;
    }
    let (mut v, mut d) = (0i64, 0);
    while p < s.len() && s[p].is_ascii_digit() {
        v = v * 10 + (s[p] - b'0') as i64;
        p += 1;
        d += 1;
    }
    *pos = p;
    if d == 0 || d > 18 { -1 } else { v }
}

pub fn read_word<'a>(s: &'a [u8], pos: &mut usize) -> &'a [u8] {
    let mut p = *pos;
    while p < s.len() && s[p] == b' ' {
        p += 1;
    }
    let st = p;
    while p < s.len() && s[p] != b' ' && s[p] != b'\n' && s[p] != b'\r' {
        p += 1;
    }
    *pos = p;
    &s[st..p]
}

pub struct RGroup {
    pub name: String,
    pub floor: i64,
    pub next: i64,
    pub unacked: Vec<i64>,
}

#[derive(Default)]
pub struct Recovered {
    pub base: i64,
    pub end: i64,
    pub bodies: Vec<Bytes>,
    pub ats: Vec<i64>,
    pub groups: Vec<RGroup>,
    pub segs: Vec<i64>,
    pub last_size: i64,
}

pub fn recover(dir: &str) -> Recovered {
    let mut r = Recovered::default();
    if fs::metadata(dir).is_err() {
        return r;
    }
    let mut acked: Vec<HashSet<i64>> = Vec::new();
    let ck = fs::read(format!("{dir}/groups.ckpt")).unwrap_or_default();
    for line in ck.split(|&b| b == b'\n') {
        if !line.starts_with(b"G ") {
            continue;
        }
        let mut pos = 2;
        let name = String::from_utf8_lossy(read_word(line, &mut pos)).into_owned();
        let floor = read_int(line, &mut pos);
        let next = read_int(line, &mut pos);
        if name.is_empty() || floor < 0 || next < floor {
            continue;
        }
        let mut g = RGroup { name, floor, next, unacked: vec![] };
        loop {
            let s = read_int(line, &mut pos);
            if s < 0 {
                break;
            }
            g.unacked.push(s);
        }
        r.groups.push(g);
        acked.push(HashSet::new());
    }
    let al = fs::read(format!("{dir}/acks.log")).unwrap_or_default();
    let mut rest = &al[..];
    while let Some(nl) = rest.iter().position(|&b| b == b'\n') {
        let line = &rest[..nl];
        rest = &rest[nl + 1..];
        if line.len() < 2 {
            continue;
        }
        let mut pos = 2;
        let name = read_word(line, &mut pos);
        let gi = r.groups.iter().position(|g| g.name.as_bytes() == name);
        match (line[0], gi) {
            (b'G', None) => {
                let floor = read_int(line, &mut pos);
                if floor >= 0 {
                    r.groups.push(RGroup { name: String::from_utf8_lossy(name).into_owned(), floor, next: floor, unacked: vec![] });
                    acked.push(HashSet::new());
                }
            }
            (b'A', Some(gi)) => loop {
                let s = read_int(line, &mut pos);
                if s < 0 {
                    break;
                }
                acked[gi].insert(s);
                if s + 1 > r.groups[gi].next {
                    r.groups[gi].next = s + 1;
                }
            },
            _ => {}
        }
    }
    let low = r.groups.iter().map(|g| g.floor).min().unwrap_or(0);
    let mut names: Vec<String> = fs::read_dir(dir)
        .map(|rd| rd.filter_map(|e| e.ok()).map(|e| e.file_name().to_string_lossy().into_owned()).collect())
        .unwrap_or_default();
    names.retain(|n| n.ends_with(".log") && n != "acks.log");
    names.sort();
    let mut expect: i64 = -1;
    let mut stop = false;
    for (si, name) in names.iter().enumerate() {
        let Ok(base) = name.trim_end_matches(".log").parse::<i64>() else { continue };
        let path = format!("{dir}/{name}");
        if expect < 0 && si + 1 < names.len() {
            if let Ok(nb) = names[si + 1].trim_end_matches(".log").parse::<i64>() {
                if nb <= low {
                    let _ = fs::remove_file(&path);
                    continue;
                }
            }
        }
        if stop {
            let _ = fs::remove_file(&path);
            continue;
        }
        let data = Bytes::from(fs::read(&path).unwrap_or_default());
        let mut n = data.len();
        let mut pos = 0;
        if expect < 0 {
            expect = base;
            r.base = base.max(low);
        }
        while pos < n {
            let start = pos;
            let seq = read_int(&data, &mut pos);
            let at = read_int(&data, &mut pos);
            let ln = read_int(&data, &mut pos);
            let crc = read_int(&data, &mut pos);
            let mut bad = seq != expect || at < 0 || ln < 0 || crc < 0 || pos >= n || data[pos] != b'\n';
            if !bad {
                pos += 1;
                bad = pos + ln as usize > n;
            }
            if !bad {
                let body = data.slice(pos..pos + ln as usize);
                bad = crc32fast::hash(&body) as i64 != crc;
                if !bad {
                    if seq >= r.base {
                        r.bodies.push(body);
                        r.ats.push(at);
                    }
                    pos += ln as usize;
                    expect += 1;
                }
            }
            if bad {
                println!("rustq: {path}: bad record at byte {start}; the log ends there");
                if let Ok(f) = OpenOptions::new().write(true).open(&path) {
                    let _ = f.set_len(start as u64);
                }
                n = start;
                stop = true;
                break;
            }
        }
        r.segs.push(base);
        r.last_size = n as i64;
    }
    if expect < 0 {
        expect = low;
        r.base = low;
    }
    r.end = expect;
    if r.base > r.end {
        r.base = r.end;
    }
    for (gi, g) in r.groups.iter_mut().enumerate() {
        if g.next > r.end {
            g.next = r.end;
        }
        let ck_next = g.next;
        let mut keep: Vec<i64> = g.unacked.iter().copied().filter(|&s| s >= r.base && !acked[gi].contains(&s)).collect();
        let hi = acked[gi].iter().map(|&k| k + 1).max().unwrap_or(0).max(g.next).min(r.end);
        let mut s = ck_next.max(r.base);
        while s < hi {
            if !acked[gi].contains(&s) {
                keep.push(s);
            }
            s += 1;
        }
        g.next = hi;
        g.floor = if keep.is_empty() { g.next } else { keep[0] };
        g.unacked = keep;
    }
    r
}
