// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj

//! The two forms of the identity keybag's `CREATE_KEYBAG`, and when the
//! second replaces the first.
//!
//! On the 13.5 key store the driver asks for a bag the enclave keeps, as
//! macOS does for the first identity of an install. On the variant-5 store it
//! asks for one the host stores: `COPY_KEYBAG` returns the wrapped bag, and
//! later boots load that.
//!
//! An enclave can refuse to keep the bag: it answers -1 with no reply image,
//! having changed no xART record. A J316s created its bag, and refused every
//! create after `reset-touchid`, which leaves that bag in the enclave, on the
//! same firmware. A J316c refused too, and created a host-stored bag when run
//! with the whole variant-5 profile, which does not isolate the variant field.
//! Nothing known to be readable beforehand tells such a Mac from one that
//! creates the bag, so the answer decides: [`create`] then asks once for a bag
//! the host stores.
//!
//! That second form, `5/0/-1`, is untested on hardware with the rest of the
//! 13.5 protocol (`set_env`, IPC header version 2).

use crate::image;
use crate::keybag::NoStoredKeyBag;
use crate::profile::{KeybagCreate, PlatformProfile};
use crate::sks::{KeyBagHandle, SKS_CLIENT_ID, SKS_IDENTITY_UUID_LEN};
use crate::SksOutcome;
use kernel::prelude::*;

/// Bag type flag: the enclave keeps the bag and loads it by the UUID it was
/// created with.
const TYPE_KEPT_BY_ENCLAVE: u32 = 0x40_0000;

/// The struct version with more fields after the UUID, and a blob after the
/// handle in the reply.
const VERSION_5: u32 = 5;

/// The mailbox status of an enclave that will not keep the bag.
const STATUS_WILL_NOT_KEEP: i8 = -1;

/// Asks for a bag the host stores.
static HOST_STORED: KeybagCreate = KeybagCreate {
    variant: VERSION_5,
    bag_type: 0,
    arg: -1,
};

impl KeybagCreate {
    /// Whether the enclave is asked to keep the bag.
    pub(crate) fn kept_by_enclave(&self) -> bool {
        self.bag_type & TYPE_KEPT_BY_ENCLAVE != 0
    }

    /// The request body. Version 2 ends at the UUID and is decoded as an
    /// exact-length message.
    pub(crate) fn body(
        &self,
        secret: &[u8],
        uuid: &[u8; SKS_IDENTITY_UUID_LEN],
    ) -> Result<image::Body> {
        let mut body = image::Body::new();
        body.put_u32(self.variant)?;
        body.put_u64(SKS_CLIENT_ID)?;
        body.put_u32(self.bag_type)?;
        body.put_i32(self.arg)?;
        body.put_blob(secret)?;
        body.put_blob(&[])?;
        body.put_blob(uuid)?;
        if self.variant == VERSION_5 {
            body.put_blob(&[])?;
            body.put_u64(0)?;
            body.put_u64(0)?;
            body.put_blob(&[])?;
        }
        Ok(body)
    }

    /// The new bag's handle in the reply body to this request: the version,
    /// the handle and, on version 5, a blob.
    pub(crate) fn handle_from(&self, body: &[u8]) -> Option<KeyBagHandle> {
        let version = u32::from_le_bytes(body.get(..4)?.try_into().ok()?);
        let handle = i32::from_le_bytes(body.get(4..8)?.try_into().ok()?);
        let end = if self.variant == VERSION_5 {
            image::read_blob(body, 8)?.1
        } else {
            8
        };
        (version == self.variant && handle >= 0 && end == body.len())
            .then(|| KeyBagHandle::from_create_reply(handle))
    }
}

/// An answered create.
pub(crate) struct Answer {
    pub(crate) out: SksOutcome,
    /// While it ran, the enclave asked for an xART record to be changed, or
    /// the driver failed an xART request.
    pub(crate) xart_touched: bool,
}

/// Whether the enclave answered `sent` by refusing to keep the bag, having
/// made nothing.
fn will_not_keep(sent: &KeybagCreate, answer: &Answer) -> bool {
    sent.kept_by_enclave()
        && answer.out.reply.status == STATUS_WILL_NOT_KEEP
        && answer.out.reply.response_size == 0
        && !answer.xart_touched
}

/// Creates the identity keybag with `send`, which sends one create and
/// returns its answer, or `None` if there was none: first as `first` has it
/// and, if the enclave will not keep the bag, once more for a bag the host
/// stores. Returns the last answer and the form it answers.
pub(crate) fn create(
    _proof: NoStoredKeyBag,
    first: &'static KeybagCreate,
    mut send: impl FnMut(&'static KeybagCreate) -> Option<Answer>,
) -> Option<(&'static KeybagCreate, SksOutcome)> {
    let answer = send(first)?;
    if !will_not_keep(first, &answer) {
        return Some((first, answer.out));
    }
    let answer = send(&HOST_STORED)?;
    Some((&HOST_STORED, answer.out))
}

/// The key store to record with a bag that `profile` created: that profile's
/// own, named by the first word of its CREATE_KEYBAG, whatever form the
/// create that succeeded took. A 13.5 store whose enclave would not keep the
/// bag creates it in the host-stored form (variant 5) and still loads it with
/// the 13.5 protocol, so recording the answered form would move that bag to a
/// variant-5 profile on T6020, or lock it out where there is none.
pub(crate) fn recorded_key_store(profile: &PlatformProfile) -> u32 {
    profile.keybag_create.variant
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_identity_create)]
mod tests {
    use super::*;
    use crate::profile::{self, KeyStore};
    use crate::sks::SksReply;
    use crate::Secret;

    /// What macOS 13.5 sends, and the T6000 and T8103 profiles with it.
    static KEPT: KeybagCreate = KeybagCreate {
        variant: 2,
        bag_type: 0x40_0000,
        arg: -1,
    };

    fn answer(status: i8, response_size: u16, xart_touched: bool) -> Option<Answer> {
        Some(Answer {
            out: SksOutcome {
                reply: SksReply {
                    selector: 1,
                    seq: 0,
                    status,
                    response_size,
                },
                response: Secret::empty(),
            },
            xart_touched,
        })
    }

    /// An enclave that already keeps an identity bag for this install, so it
    /// keeps no second one, and what it was sent.
    struct Enclave {
        keeps_one: bool,
        sent: [Option<KeybagCreate>; 3],
    }

    impl Enclave {
        fn new(keeps_one: bool) -> Self {
            Enclave {
                keeps_one,
                sent: [None; 3],
            }
        }

        fn create(&mut self, request: &KeybagCreate) -> Option<Answer> {
            let next = self.sent.iter().position(Option::is_none)?;
            self.sent[next] = Some(*request);
            if request.kept_by_enclave() && self.keeps_one {
                return answer(-1, 0, false);
            }
            self.keeps_one |= request.kept_by_enclave();
            answer(0, 48, true)
        }
    }

    /// Runs one provisioning on `enclave`: the form that was answered last,
    /// and its status.
    fn provision(enclave: &mut Enclave, first: &'static KeybagCreate) -> (KeybagCreate, i8) {
        let (form, out) = create(NoStoredKeyBag::for_test(), first, |r| enclave.create(r))
            .expect("the enclave answers");
        (*form, out.reply.status)
    }

    /// Setting Touch ID up again: the first setup's bag is still in the
    /// enclave, and the host no longer has its record.
    #[test]
    fn a_second_setup_gets_a_host_stored_bag() {
        for profile in [&profile::T8103, &profile::T6000, &profile::T6020_SEPOS13] {
            let first = &profile.keybag_create;
            let mut enclave = Enclave::new(false);
            assert!(provision(&mut enclave, first) == (*first, 0));
            assert!(enclave.sent == [Some(*first), None, None]);

            enclave.sent = [None; 3];
            let (form, status) = provision(&mut enclave, first);
            assert_eq!(status, 0);
            assert!(!form.kept_by_enclave());
            assert!(enclave.sent == [Some(*first), Some(form), None]);
        }
    }

    /// A bag made by the fallback form records its profile's key store, and
    /// that profile, and no other, still speaks to it.
    #[test]
    fn a_fallback_bag_records_the_profiles_key_store() {
        for p in [&profile::T8103, &profile::T6000, &profile::T6020_SEPOS13] {
            let mut enclave = Enclave::new(true);
            let (form, status) = provision(&mut enclave, &p.keybag_create);
            assert_eq!(status, 0);
            assert!(form == HOST_STORED);
            let recorded = recorded_key_store(p);
            assert!(recorded != form.variant);
            assert!(profile::speaks_key_store(p, Some(recorded)));
            // Recording the answered form instead would lock the bag out.
            assert!(!profile::speaks_key_store(p, Some(form.variant)));
        }
        // On T6020 the 13.5 bag stays on the 13.5 profile after an update.
        let recorded = recorded_key_store(&profile::T6020_SEPOS13);
        assert!(profile::for_key_store_variant(&profile::T6020, recorded)
            .is_some_and(|p| p.name == profile::T6020_SEPOS13.name));
    }

    /// A refused host-stored create is the last one.
    #[test]
    fn both_forms_refused_is_a_refusal() {
        let mut sent = 0;
        let (form, out) = create(NoStoredKeyBag::for_test(), &KEPT, |_| {
            sent += 1;
            answer(-1, 0, false)
        })
        .expect("the enclave answers");
        assert_eq!(sent, 2);
        assert!(*form == HOST_STORED);
        assert_eq!(out.reply.status, -1);
    }

    #[test]
    fn nothing_else_sends_a_second_create() {
        // A decoding error (-13), a policy refusal (-8), a refusal with a
        // reply image, and one after an xART change or failure.
        for (status, size, touched) in [
            (-13, 0, false),
            (-8, 0, false),
            (-1, 40, false),
            (-1, 0, true),
            (0, 0, false),
        ] {
            let mut sent = 0;
            let (form, out) = create(NoStoredKeyBag::for_test(), &KEPT, |_| {
                sent += 1;
                answer(status, size, touched)
            })
            .expect("the enclave answers");
            assert_eq!(sent, 1);
            assert!(*form == KEPT);
            assert_eq!(out.reply.status, status);
        }
        // No answer: a bag may exist, so nothing more is sent.
        let mut sent = 0;
        assert!(create(NoStoredKeyBag::for_test(), &KEPT, |_| {
            sent += 1;
            None
        })
        .is_none());
        assert_eq!(sent, 1);
        // The variant-5 store's own create was host-stored already.
        let mut sent = 0;
        let refused = create(
            NoStoredKeyBag::for_test(),
            &profile::T6020.keybag_create,
            |_| {
                sent += 1;
                answer(-1, 0, false)
            },
        );
        assert!(refused.is_some_and(|(form, _)| *form == profile::T6020.keybag_create));
        assert_eq!(sent, 1);
    }

    /// The bytes both key stores have been sent since before [`create`].
    #[test]
    fn request_bodies() -> Result {
        let secret = [0xa5u8; 32];
        let uuid = [0x5au8; 16];
        let mut kept = KVec::new();
        for part in [
            &2u32.to_le_bytes()[..],
            &SKS_CLIENT_ID.to_le_bytes(),
            &0x40_0000u32.to_le_bytes(),
            &(-1i32).to_le_bytes(),
            &32u32.to_le_bytes(),
            &secret,
            &0u32.to_le_bytes(),
            &16u32.to_le_bytes(),
            &uuid,
        ] {
            kept.extend_from_slice(part, GFP_KERNEL)?;
        }
        assert!(KEPT.body(&secret, &uuid)?.as_slice() == &kept[..]);

        let mut stored = KVec::new();
        stored.extend_from_slice(&kept, GFP_KERNEL)?;
        stored[..4].copy_from_slice(&5u32.to_le_bytes());
        stored[12..16].fill(0);
        stored.extend_from_slice(&[0; 24], GFP_KERNEL)?;
        assert!(HOST_STORED.body(&secret, &uuid)?.as_slice() == &stored[..]);
        Ok(())
    }

    #[test]
    fn replies_are_read_in_the_form_that_was_sent() {
        let kept = [2, 0, 0, 0, 7, 0, 0, 0];
        let stored = [5, 0, 0, 0, 7, 0, 0, 0, 4, 0, 0, 0, 1, 2, 3, 4];
        let handle = |form: &KeybagCreate, body: &[u8]| form.handle_from(body).map(|h| h.value());
        assert_eq!(handle(&KEPT, &kept), Some(7));
        assert_eq!(handle(&HOST_STORED, &stored), Some(7));
        assert_eq!(handle(&KEPT, &stored), None);
        assert_eq!(handle(&HOST_STORED, &kept), None);
        for len in 0..kept.len() {
            assert_eq!(handle(&KEPT, &kept[..len]), None);
        }
        for len in 0..stored.len() {
            assert_eq!(handle(&HOST_STORED, &stored[..len]), None);
        }
        // A negative handle.
        assert_eq!(handle(&KEPT, &[2, 0, 0, 0, 0xff, 0xff, 0xff, 0xff]), None);
    }

    /// Provisioning takes the reply's shape and the bag's UUID from the form
    /// alone, so each profile's must be its key store's.
    #[test]
    fn each_profile_sends_its_key_stores_form() {
        for p in [&profile::T8103, &profile::T6000, &profile::T6020_SEPOS13] {
            assert!(matches!(p.key_store, KeyStore::Sepos13 { .. }));
            assert!(p.keybag_create == KEPT);
        }
        for p in [
            &profile::T6020,
            &profile::T8112,
            &profile::T8122,
            &profile::T8132,
            &profile::T8132_R3,
            &profile::T8140,
            &profile::T8142,
            &profile::T8152,
            &profile::T6030,
            &profile::T6031,
            &profile::T6040,
            &profile::T6041,
            &profile::T6050,
        ] {
            assert!(p.key_store == KeyStore::Variant5);
            assert!(p.keybag_create == HOST_STORED);
        }
    }
}
