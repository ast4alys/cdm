use std::io;
use std::ptr::null_mut;

use windows_sys::Win32::Foundation::{ERROR_MORE_DATA, HANDLE, INVALID_HANDLE_VALUE};
use windows_sys::Win32::Storage::FileSystem::{
    FindFirstVolumeW, FindNextVolumeW, FindVolumeClose, GetDiskFreeSpaceExW, GetVolumeInformationW,
    GetVolumePathNamesForVolumeNameW,
};

use crate::model::{StorageUsage, StorageVolume};

struct VolumeSearch(HANDLE);

impl Drop for VolumeSearch {
    fn drop(&mut self) {
        // Volume searches use FindVolumeClose rather than CloseHandle.
        unsafe { FindVolumeClose(self.0) };
    }
}

pub(crate) fn read_storage() -> Vec<StorageVolume> {
    let mut name = [0u16; 64];
    // A volume GUID path and its terminator fit in this buffer.
    let search = unsafe { FindFirstVolumeW(name.as_mut_ptr(), name.len() as u32) };
    if search == INVALID_HANDLE_VALUE {
        return Vec::new();
    }
    let search = VolumeSearch(search);
    let mut volumes = Vec::new();
    loop {
        if let Some(volume) = read_volume(&name) {
            volumes.push(volume);
        }
        if unsafe { FindNextVolumeW(search.0, name.as_mut_ptr(), name.len() as u32) } == 0 {
            break;
        }
    }
    volumes.sort_by(|left, right| left.mount_point().cmp(right.mount_point()));
    volumes
}

fn read_volume(name: &[u16]) -> Option<StorageVolume> {
    let mounts = mount_points(name)?;
    let mut paths: Vec<_> = mounts
        .split_inclusive(|&unit| unit == 0)
        .take_while(|path| path.len() > 1)
        .collect();
    // Report the volume once, preferring a drive root to nested mount points.
    paths.sort_by(|left, right| left.len().cmp(&right.len()).then_with(|| left.cmp(right)));
    for path in paths {
        let (mut available, mut total, mut free) = (0, 0, 0);
        // Mount points from GetVolumePathNamesForVolumeNameW include a trailing
        // separator and the NUL terminator.
        if unsafe { GetDiskFreeSpaceExW(path.as_ptr(), &mut available, &mut total, &mut free) } == 0
            || total == 0
        {
            continue;
        }
        return Some(StorageVolume::new(
            wide_text(path),
            volume_label(path).unwrap_or_else(|| wide_text(name)),
            StorageUsage::new(total, total.saturating_sub(free), available.min(total)),
        ));
    }
    None
}

fn mount_points(name: &[u16]) -> Option<Vec<u16>> {
    let mut mounts = vec![0u16; 256];
    loop {
        let mut length = 0;
        // Both buffers live through the call, and the mount list is double-NUL terminated.
        if unsafe {
            GetVolumePathNamesForVolumeNameW(
                name.as_ptr(),
                mounts.as_mut_ptr(),
                mounts.len() as u32,
                &mut length,
            )
        } != 0
        {
            mounts.truncate(length as usize);
            return Some(mounts);
        }
        let error = io::Error::last_os_error();
        if error.raw_os_error() != Some(ERROR_MORE_DATA as i32) || length as usize <= mounts.len() {
            return None;
        }
        mounts
            .try_reserve_exact(length as usize - mounts.len())
            .ok()?;
        mounts.resize(length as usize, 0);
    }
}

fn volume_label(path: &[u16]) -> Option<String> {
    let mut label = [0u16; 261];
    // Only request the volume label. An unnamed volume still has its GUID.
    let ok = unsafe {
        GetVolumeInformationW(
            path.as_ptr(),
            label.as_mut_ptr(),
            label.len() as u32,
            null_mut(),
            null_mut(),
            null_mut(),
            null_mut(),
            0,
        )
    };
    (ok != 0 && label[0] != 0).then(|| wide_text(&label))
}

fn wide_text(units: &[u16]) -> String {
    String::from_utf16_lossy(units.split(|&unit| unit == 0).next().unwrap_or_default())
}
