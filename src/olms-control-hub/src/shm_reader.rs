// Copyright (C) 2026 Francesco Nano
//
// This file is part of the Open Live Mixing System (OLMS).
//
// OLMS is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.
//
// Created with AI collaboration. Visit: https://openlivemixingsystem.org/

//! Lock-free read-only POSIX SHM SeqLock meter reader + `0.01 dB` encoder.

use std::ffi::CString;
use std::ptr;
use std::sync::atomic::{fence, Ordering};
use std::time::{Duration, Instant};

use crate::protocol::{ShmMeterBlock, ShmMeterPayload, METER_SHM_MAGIC, METER_SHM_VERSION};

pub const CLIP_THRESHOLD_LIN: f32 = 0.9999;
pub const CLIP_HOLD_DURATION: Duration = Duration::from_secs(3);

/// Converts linear amplitude `[0..]` into centidecibels `int16` (`0.01 dB` step, `-120.00..+12.00 dBFS`).
#[inline]
pub fn linear_to_cdb(peak: f32) -> i16 {
    if !peak.is_finite() || peak <= 1e-6 {
        return -12000;
    }
    let cdb = 20.0_f32 * peak.log10() * 100.0_f32;
    cdb.clamp(-12000.0, 1200.0).round() as i16
}

/// Converts gain reduction (linear attenuation `<= 1.0` or positive dB magnitude) into centidecibels `<= 0`.
#[inline]
pub fn gr_to_cdb(gr: f32) -> i16 {
    if !gr.is_finite() || gr <= 0.0 {
        return 0;
    }
    let cdb = if gr <= 1.0 {
        if gr <= 1e-6 {
            -12000.0
        } else {
            20.0_f32 * gr.log10() * 100.0_f32
        }
    } else {
        -(gr * 100.0_f32)
    };
    cdb.clamp(-12000.0, 0.0).round() as i16
}

/// Tracks 3-second clip holds and exposes a Global Clip Alert channel hint.
#[derive(Debug, Clone)]
pub struct ClipTracker {
    ch_hold_until: [Option<Instant>; 48],
    master_hold_until: Option<Instant>,
}

impl Default for ClipTracker {
    fn default() -> Self {
        Self {
            ch_hold_until: [None; 48],
            master_hold_until: None,
        }
    }
}

impl ClipTracker {
    /// Updates clip holds from a fresh SHM snapshot. Returns `(global_clip, first_clip_ch)`.
    pub fn update(&mut self, snap: &ShmMeterPayload, now: Instant) -> (bool, Option<u16>) {
        let mut first_ch: Option<u16> = None;
        let mut any_clip = false;

        for (i, slot) in self.ch_hold_until.iter_mut().enumerate() {
            if snap.ch_peak[i] >= CLIP_THRESHOLD_LIN {
                *slot = Some(now + CLIP_HOLD_DURATION);
            } else if let Some(until) = *slot {
                if now >= until {
                    *slot = None;
                }
            }
            if slot.is_some() {
                any_clip = true;
                if first_ch.is_none() {
                    first_ch = Some(i as u16);
                }
            }
        }

        if snap.master_l_peak >= CLIP_THRESHOLD_LIN || snap.master_r_peak >= CLIP_THRESHOLD_LIN {
            self.master_hold_until = Some(now + CLIP_HOLD_DURATION);
        } else if let Some(until) = self.master_hold_until {
            if now >= until {
                self.master_hold_until = None;
            }
        }
        if self.master_hold_until.is_some() {
            any_clip = true;
        }
        (any_clip, first_ch)
    }
}

/// Read-only POSIX shared memory SeqLock consumer.
pub struct ShmMeterReader {
    shm_name: String,
    fd: libc::c_int,
    ptr: *const ShmMeterBlock,
    inode: u64,
}

unsafe impl Send for ShmMeterReader {}
unsafe impl Sync for ShmMeterReader {}

impl Drop for ShmMeterReader {
    fn drop(&mut self) {
        self.close();
    }
}

impl ShmMeterReader {
    pub fn new(shm_name: impl Into<String>) -> Self {
        Self {
            shm_name: shm_name.into(),
            fd: -1,
            ptr: ptr::null(),
            inode: 0,
        }
    }

    pub fn is_open(&self) -> bool {
        !self.ptr.is_null()
    }

    pub fn close(&mut self) {
        if !self.ptr.is_null() {
            unsafe {
                libc::munmap(self.ptr as *mut libc::c_void, std::mem::size_of::<ShmMeterBlock>());
            }
            self.ptr = ptr::null();
        }
        if self.fd >= 0 {
            unsafe {
                libc::close(self.fd);
            }
            self.fd = -1;
        }
        self.inode = 0;
    }

    pub fn open(&mut self) -> bool {
        self.close();
        if !self.shm_name.starts_with('/') {
            return false;
        }
        let Ok(c_name) = CString::new(self.shm_name.as_str()) else {
            return false;
        };
        let fd = unsafe { libc::shm_open(c_name.as_ptr(), libc::O_RDONLY, 0) };
        if fd < 0 {
            return false;
        }
        let mut st: libc::stat = unsafe { std::mem::zeroed() };
        if unsafe { libc::fstat(fd, &mut st) } != 0
            || (st.st_size as usize) < std::mem::size_of::<ShmMeterBlock>()
        {
            unsafe { libc::close(fd) };
            return false;
        }
        let mapped = unsafe {
            libc::mmap(
                ptr::null_mut(),
                std::mem::size_of::<ShmMeterBlock>(),
                libc::PROT_READ,
                libc::MAP_SHARED,
                fd,
                0,
            )
        };
        if mapped == libc::MAP_FAILED {
            unsafe { libc::close(fd) };
            return false;
        }
        let block = mapped as *const ShmMeterBlock;
        let magic = unsafe { ptr::read_volatile(&(*block).magic) };
        let version = unsafe { ptr::read_volatile(&(*block).version) };
        if magic != METER_SHM_MAGIC || version != METER_SHM_VERSION {
            unsafe {
                libc::munmap(mapped, std::mem::size_of::<ShmMeterBlock>());
                libc::close(fd);
            }
            return false;
        }
        self.fd = fd;
        self.ptr = block;
        self.inode = st.st_ino;
        true
    }

    /// Detects if `olms-engine` recreated `/dev/shm/olms-meters` (called only on stall).
    pub fn reopen_if_replaced(&mut self) -> bool {
        if !self.is_open() {
            return self.open();
        }
        let path = format!("/dev/shm{}", self.shm_name);
        let Ok(c_path) = CString::new(path.as_str()) else {
            return false;
        };
        let mut st: libc::stat = unsafe { std::mem::zeroed() };
        if unsafe { libc::stat(c_path.as_ptr(), &mut st) } != 0 {
            self.close();
            return false;
        }
        if st.st_ino != self.inode {
            return self.open();
        }
        true
    }

    /// Non-blocking tear-free SeqLock read. Returns `(seq, payload)` if consistent.
    #[inline]
    pub fn try_read(&self) -> Option<(u64, ShmMeterPayload)> {
        if self.ptr.is_null() {
            return None;
        }
        unsafe { try_read_block(&*self.ptr) }
    }
}

/// Tear-free SeqLock read from a `ShmMeterBlock` reference (used by unit tests too).
#[inline]
pub fn try_read_block(block: &ShmMeterBlock) -> Option<(u64, ShmMeterPayload)> {
    let s1 = block.seq.load(Ordering::Acquire);
    if (s1 & 1) != 0 {
        return None;
    }
    let payload = unsafe { ptr::read_volatile(&block.payload) };
    fence(Ordering::Acquire);
    let s2 = block.seq.load(Ordering::Relaxed);
    if s1 == s2 {
        Some((s1, payload))
    } else {
        None
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::AtomicBool;
    use std::sync::Arc;
    use std::thread;

    #[test]
    fn linear_to_cdb_accuracy() {
        assert_eq!(linear_to_cdb(0.0), -12000);
        assert_eq!(linear_to_cdb(1.0), 0);
        assert_eq!(linear_to_cdb(0.5), -602);
        assert_eq!(linear_to_cdb(2.0), 602);
        assert_eq!(linear_to_cdb(f32::NAN), -12000);
    }

    #[test]
    fn clip_tracker_hold_and_release() {
        let mut ct = ClipTracker::default();
        let t0 = Instant::now();
        let mut p = ShmMeterPayload::default();
        p.ch_peak[5] = 1.02;
        assert_eq!(ct.update(&p, t0), (true, Some(5)));
        p.ch_peak[5] = 0.2;
        assert_eq!(ct.update(&p, t0 + Duration::from_secs(1)), (true, Some(5)));
        assert_eq!(ct.update(&p, t0 + Duration::from_secs(4)), (false, None));
    }

    #[test]
    fn seqlock_rejects_torn_reads_under_contention() {
        let block = Arc::new(ShmMeterBlock {
            magic: METER_SHM_MAGIC,
            version: METER_SHM_VERSION,
            _pad0: [0; 56],
            seq: std::sync::atomic::AtomicU64::new(0),
            _pad1: [0; 56],
            payload: ShmMeterPayload::default(),
        });
        let stop = Arc::new(AtomicBool::new(false));
        let bw = block.clone();
        let sw = stop.clone();

        let writer = thread::spawn(move || {
            let mut n: u64 = 1;
            while !sw.load(Ordering::Relaxed) {
                let s = bw.seq.load(Ordering::Relaxed);
                bw.seq.store(s + 1, Ordering::Release);
                fence(Ordering::Release);
                let raw = (&bw.payload as *const ShmMeterPayload) as *mut ShmMeterPayload;
                unsafe {
                    (*raw).block_counter = n;
                    (*raw).ch_peak[0] = n as f32;
                    (*raw).ch_peak[47] = n as f32;
                }
                bw.seq.store(s + 2, Ordering::Release);
                n += 1;
            }
        });

        let mut ok_reads = 0usize;
        for _ in 0..50_000 {
            if let Some((_s, snap)) = try_read_block(&block) {
                assert_eq!(snap.ch_peak[0], snap.ch_peak[47]);
                ok_reads += 1;
            }
        }
        stop.store(true, Ordering::Relaxed);
        writer.join().unwrap();
        assert!(ok_reads > 0);
    }
}
