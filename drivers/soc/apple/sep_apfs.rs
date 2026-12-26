// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj

//! Isolation boundary for in-kernel APFS metadata parsing.
//!
//! When `CONFIG_APPLE_SEP_XART_APFS` is enabled, this module wires the
//! read-only APFS readers (`xart_apfs`, `apfs_read`, `sensor_factory`) into
//! core SEP and xART code. When disabled, in-kernel APFS parsing is omitted
//! completely: xART container extent lookup fails closed with `-EOPNOTSUPP`
//! through [`crate::xart_store::DisabledExtentResolver`] and factory sensor
//! records must come from packaged firmware files.

use kernel::prelude::*;

/// A per-device sensor record (the calibration or the signed root key): the
/// packaged file, or this Mac's own factory record.
pub(crate) enum SensorRecord {
    Packaged(kernel::firmware::Firmware),
    Factory(KVVec<u8>),
}

impl SensorRecord {
    pub(crate) fn bytes(&self) -> &[u8] {
        match self {
            SensorRecord::Packaged(fw) => fw.data(),
            SensorRecord::Factory(bytes) => bytes,
        }
    }
}

/// This Mac's factory sensor records, or why they cannot be used.
pub(crate) type FactoryRecords =
    core::result::Result<crate::sensor_factory::Records<KVVec<u8>>, crate::apfs_read::Refusal>;

/// A kernel-owned copy of one factory record, for a single sensor request.
pub(crate) fn copy_record(bytes: &[u8]) -> crate::apfs_read::Read<KVVec<u8>> {
    let mut copy = KVVec::new();
    copy.extend_from_slice(bytes, GFP_KERNEL)
        .map_err(|_| crate::apfs_read::Refusal::NoMemory)?;
    Ok(copy)
}

#[cfg(CONFIG_APPLE_SEP_XART_APFS)]
mod enabled {
    use super::*;
    use crate::{apfs_read, dt, image, sensor_factory, shim, xart_apfs, xart_store};

    /// The iBoot System Container's block device, opened read-only.
    struct FactoryDisk(shim::StoreFile);

    impl apfs_read::Media for FactoryDisk {
        type Buf = KVVec<u8>;

        fn size(&self) -> apfs_read::Read<u64> {
            self.0.size().map_err(|_| apfs_read::Refusal::Io)
        }

        fn buffer(&self, len: usize) -> apfs_read::Read<KVVec<u8>> {
            let mut buf = KVVec::new();
            buf.resize(len, 0, GFP_KERNEL)
                .map_err(|_| apfs_read::Refusal::NoMemory)?;
            Ok(buf)
        }

        fn read(&self, offset: u64, buf: &mut [u8]) -> apfs_read::Read<()> {
            self.0
                .read_exact(offset, buf)
                .map_err(|_| apfs_read::Refusal::Io)
        }
    }

    /// Reads this Mac's factory sensor records from the container the xART
    /// store also uses, never writing to it. The container must hold this
    /// boot's volume group; `root_key` adds the signed root key.
    pub(crate) fn read_factory_records(root_key: bool) -> FactoryRecords {
        let group = dt::preboot_uuid().ok_or(apfs_read::Refusal::Unbound)?;
        let file = shim::StoreFile::open_internal_block(xart_store::OWNER_LABEL, false)
            .map_err(|_| apfs_read::Refusal::Unavailable)?;
        let sha256 = |bytes: &[u8]| image::sha256(bytes).map_err(|_| apfs_read::Refusal::NoMemory);
        sensor_factory::read(&FactoryDisk(file), &group, root_key, &sha256)
    }

    pub(crate) fn default_extent_resolver() -> xart_apfs::ApfsExtentResolver {
        xart_apfs::ApfsExtentResolver
    }
}

#[cfg(CONFIG_APPLE_SEP_XART_APFS)]
pub(crate) use enabled::{default_extent_resolver, read_factory_records};

#[cfg(not(CONFIG_APPLE_SEP_XART_APFS))]
pub(crate) mod apfs_read_stub {
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    pub(crate) enum Refusal {
        #[allow(dead_code)]
        Unavailable,
        NoMemory,
        Unsupported,
        Absent,
    }

    impl Refusal {
        pub(crate) fn reason(self) -> &'static str {
            match self {
                Refusal::Unavailable => "the iBoot System Container is not available",
                Refusal::NoMemory => "out of memory",
                Refusal::Unsupported => "in-kernel APFS parsing is disabled",
                Refusal::Absent => "no such record",
            }
        }
    }

    pub(crate) type Read<T> = core::result::Result<T, Refusal>;
}

#[cfg(not(CONFIG_APPLE_SEP_XART_APFS))]
pub(crate) mod sensor_factory_stub {
    use super::apfs_read_stub::Read;

    pub(crate) struct Records<B> {
        pub(crate) calibration: Read<B>,
        pub(crate) resealed: bool,
        pub(crate) root_key: Option<Read<B>>,
    }
}

#[cfg(not(CONFIG_APPLE_SEP_XART_APFS))]
pub(crate) fn read_factory_records(_root_key: bool) -> FactoryRecords {
    Err(crate::apfs_read::Refusal::Unsupported)
}

#[cfg(not(CONFIG_APPLE_SEP_XART_APFS))]
pub(crate) fn default_extent_resolver() -> crate::xart_store::DisabledExtentResolver {
    crate::xart_store::DisabledExtentResolver
}
