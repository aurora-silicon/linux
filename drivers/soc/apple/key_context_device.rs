// SPDX-License-Identifier: GPL-2.0-only OR MIT
//! Authorization contexts on `/dev/sep-key` (`SEP_KEY_CTX_*` in
//! `include/uapi/linux/apple-sep.h`, a design draft).

use super::*;
use crate::key_context::Context;

#[derive(Clone, Copy)]
#[repr(C)]
pub(super) struct Buffer {
    pub(super) len: u32,
    pub(super) reserved: u32,
    pub(super) ptr: u64,
}
/// `flags` NEW_BAG: the context authorizes keys under `uid`'s bag (root or
/// that user). `lifetime_s`: how long one authentication authorizes, from
/// that authentication, 1 s to `key_context::LIFETIME_MAX_S`.
#[repr(C)]
struct NewContext {
    flags: u32,
    fd: i32,
    uid: u32,
    lifetime_s: u32,
    /// In: 0.
    reserved: [u32; 2],
}
const NEW_BAG: u32 = 1;
/// ECIES to a P-256 key: the uncompressed ephemeral point, then the 16-byte
/// tag; the IV is derived, so this is all that is not ciphertext.
const SEALED_OVERHEAD: usize = crate::refkey_seal::POINT_LEN + 16;
const UNCOMPRESSED_POINT: u8 = 0x04;
const METHOD_TOUCH: u32 = 1;
const OUTCOME_OK: u32 = 0;
const OUTCOME_NOT_MATCHED: u32 = 1;
const OUTCOME_FAILED: u32 = 5;
#[repr(C)]
struct Authenticate {
    id: u64,
    timeout_ms: u32,
    method: u32,
    outcome: u32,
    reserved: u32,
}
/// Password authentication of a bag context: the enclave checks the
/// password against that bag (and counts a wrong one) into a fresh credential
/// that becomes the context's grant. The kernel wipes its copy.
#[repr(C)]
struct AuthPassword {
    id: u64,
    timeout_ms: u32,
    outcome: u32,
    password: keys::Password,
}
/// Binds a context, before AUTH, to the key in `handle` for the
/// `key_context::SCOPE_*` operations in `ops`.
#[repr(C)]
struct ContextBind {
    ops: u32,
    reserved: u32,
    handle: Buffer,
}
#[repr(C)]
struct Query {
    phase: u32,
    cleanup: u32,
    reason: i32,
    activity_flags: u32,
    /// Out: 0.
    reserved: [u32; 2],
}
#[repr(C)]
struct Revoke {
    timeout_ms: u32,
    reserved: u32,
}
#[repr(C)]
struct ContextSign {
    id: u64,
    timeout_ms: u32,
    context_fd: i32,
    blob_len: u32,
    reserved: u32,
    blob_ptr: u64,
    digest: [u8; 32],
    sig_len: u32,
    reserved2: u32,
    signature: [u8; 72],
}
#[repr(C)]
struct ContextDecrypt {
    id: u64,
    timeout_ms: u32,
    context_fd: i32,
    blob: Buffer,
    sealed: Buffer,
    plain: Buffer,
}

static_assert!(core::mem::size_of::<NewContext>() == 24);
static_assert!(core::mem::size_of::<Authenticate>() == 24);
static_assert!(core::mem::size_of::<ContextBind>() == 24);
static_assert!(core::mem::size_of::<AuthPassword>() == 16 + 8 + keys::PASSWORD_MAX);
static_assert!(core::mem::size_of::<Query>() == 24);
static_assert!(core::mem::size_of::<Revoke>() == 8);
static_assert!(core::mem::size_of::<ContextSign>() == 144);
static_assert!(core::mem::size_of::<ContextDecrypt>() == 64);
// SAFETY: fixed-width repr(C) layouts, no padding, all bit patterns valid.
unsafe impl kernel::transmute::FromBytes for NewContext {}
unsafe impl kernel::transmute::AsBytes for NewContext {}
unsafe impl kernel::transmute::FromBytes for Authenticate {}
unsafe impl kernel::transmute::AsBytes for Authenticate {}
unsafe impl kernel::transmute::FromBytes for AuthPassword {}
unsafe impl kernel::transmute::FromBytes for ContextBind {}
unsafe impl kernel::transmute::AsBytes for AuthPassword {}
unsafe impl kernel::transmute::AsBytes for Query {}
unsafe impl kernel::transmute::FromBytes for Revoke {}
unsafe impl kernel::transmute::FromBytes for ContextSign {}
unsafe impl kernel::transmute::AsBytes for ContextSign {}
unsafe impl kernel::transmute::FromBytes for ContextDecrypt {}
unsafe impl kernel::transmute::AsBytes for ContextDecrypt {}

const NEW: u32 = kernel::ioctl::_IOWR::<NewContext>(crate::key::MAGIC, 0x40);
const AUTH: u32 = kernel::ioctl::_IOWR::<Authenticate>(crate::key::MAGIC, 0x41);
const AUTH_PASSWORD: u32 = kernel::ioctl::_IOWR::<AuthPassword>(crate::key::MAGIC, 0x46);
const BIND: u32 = kernel::ioctl::_IOW::<ContextBind>(crate::key::MAGIC, 0x47);
const QUERY: u32 = kernel::ioctl::_IOR::<Query>(crate::key::MAGIC, 0x42);
const REVOKE: u32 = kernel::ioctl::_IOW::<Revoke>(crate::key::MAGIC, 0x43);
const SIGN: u32 = kernel::ioctl::_IOWR::<ContextSign>(crate::key::MAGIC, 0x44);
const DECRYPT: u32 = kernel::ioctl::_IOWR::<ContextDecrypt>(crate::key::MAGIC, 0x45);

pub(super) fn handles(cmd: u32) -> bool {
    matches!(cmd, NEW | SIGN | DECRYPT)
}

extern "C" {
    fn sep_context_file_new(
        context: *mut c_void,
        release: unsafe extern "C" fn(*mut c_void),
        ioctl: unsafe extern "C" fn(*mut c_void, c_uint, c_ulong) -> c_long,
        file: *mut *mut c_void,
        fd: *mut c_int,
    ) -> c_int;
    fn sep_context_file_finish(file: *mut c_void, fd: c_int, install: bool);
    fn sep_context_file_get(fd: c_int, context: *mut *mut c_void) -> *mut c_void;
    fn sep_context_file_put(file: *mut c_void);
}

pub(super) fn deadline(timeout_ms: u32) -> Result<u64> {
    if !(1..=120_000).contains(&timeout_ms) {
        return Err(EINVAL);
    }
    Ok(crate::shim::monotonic_ns().saturating_add(u64::from(timeout_ms) * 1_000_000))
}

fn read(buffer: &Buffer, min: usize) -> Result<KVec<u8>> {
    if buffer.reserved != 0 || !(min..=keys::HANDLE_MAX).contains(&(buffer.len as usize)) {
        return Err(EINVAL);
    }
    let mut data = KVec::new();
    data.resize(
        buffer.len as usize,
        0,
        kernel::alloc::flags::GFP_KERNEL_ACCOUNT,
    )?;
    UserSlice::new(UserPtr::from_addr(buffer.ptr as usize), data.len())
        .reader()
        .read_slice(&mut data)?;
    Ok(data)
}

/// The record behind a handle the context may authorize: a user-presence
/// key under the context's own bag. Every context has a bag (NEW refuses
/// one without); identity-bag keys are never authorized by a context.
fn decode_record(handle: &[u8], bag: Option<u32>) -> Result<KVec<u8>> {
    let h = keys::decode_any_handle_bytes(handle)?;
    let allowed = match bag {
        None => false,
        Some(uid) => h.uid == Some(uid) && h.flags == keys::HANDLE_USER_BAG,
    };
    if !allowed {
        return Err(EOPNOTSUPP);
    }
    let mut record = KVec::new();
    record.extend_from_slice(h.blob, kernel::alloc::flags::GFP_KERNEL_ACCOUNT)?;
    Ok(record)
}

fn get_context(fd: i32) -> Result<Arc<Context>> {
    let mut pointer = core::ptr::null_mut();
    // SAFETY: the shim validates the file operations and holds an fget reference.
    let file = unsafe { sep_context_file_get(fd, &mut pointer) };
    if file.is_null() {
        return Err(EBADF);
    }
    // SAFETY: the file owns this foreign Arc until the matching put below.
    let context: Arc<Context> = unsafe { <Arc<Context> as ForeignOwnable>::borrow(pointer) }.into();
    // SAFETY: release exactly the reference returned by file_get.
    unsafe { sep_context_file_put(file) };
    Ok(context)
}

impl File {
    fn context(&self, fd: i32) -> Result<Arc<Context>> {
        let context = get_context(fd)?;
        if !Arc::ptr_eq(&context.sep, &self.sep) {
            return Err(EXDEV);
        }
        context.check_owner()?;
        context.check_domain()?;
        Ok(context)
    }

    fn context_execute(
        &self,
        context: &Arc<Context>,
        request: Arc<Request>,
    ) -> Result<crate::key_request::Output> {
        context.register(&request.completion)?;
        let result = (|| {
            SepData::queue_context_command(self.sep.clone(), request.clone())?;
            request.completion.wait_ready()?;
            context.claim(&request.completion)
        })();
        context.forget(&request.completion);
        result
    }

    pub(super) fn context_ioctl(&self, cmd: u32, user: UserPtr) -> Result {
        self.check_api()?;
        if self.context_generation != self.sep.key_context_generation.load(Relaxed) {
            return Err(ENODEV);
        }
        if cmd == NEW {
            let mut out: NewContext = UserSlice::new(user, core::mem::size_of::<NewContext>()).reader().read()?;
            // A context belongs to one account's key bag: NEW_BAG is
            // required. A context with no bag would reach identity-bag keys
            // that nothing revokes at an account's lock or logout.
            if out.flags != NEW_BAG || out.fd != -1 || out.reserved != [0; 2] {
                return Err(EINVAL);
            }
            crate::key_context::lifetime_ns(out.lifetime_s)?;
            keys::bag_user(out.uid)?;
            keys::require_admin_or(out.uid)?;
            let bag = Some(out.uid);
            let context = Context::new(
                self.sep.clone(),
                self.context_generation,
                bag,
                crate::shim::current_euid(),
                out.lifetime_s,
            )?;
            let pointer = context.clone().into_foreign();
            let mut file = core::ptr::null_mut();
            let mut fd = -1;
            // SAFETY: ownership transfers to C only on success; callbacks match.
            let status = unsafe {
                sep_context_file_new(pointer, release_context, context_ioctl, &mut file, &mut fd)
            };
            if status != 0 {
                // SAFETY: failed creation did not consume this foreign Arc.
                drop(unsafe { <Arc<Context> as ForeignOwnable>::from_foreign(pointer) });
                context.close();
                return Err(Error::from_errno(status));
            }
            out.fd = fd;
            let result = UserSlice::new(user, core::mem::size_of::<NewContext>()).writer().write(&out);
            // SAFETY: reserved fd and file belong to this task. Install only
            // after copyout; failure releases both and asynchronously closes.
            unsafe { sep_context_file_finish(file, fd, result.is_ok()) };
            return result;
        }
        if cmd == SIGN {
            let mut out: ContextSign = UserSlice::new(user, 144).reader().read()?;
            if out.reserved != 0
                || out.reserved2 != 0
                || out.sig_len != 0
                || out.signature != [0; 72]
            {
                return Err(EINVAL);
            }
            let deadline_ns = deadline(out.timeout_ms)?;
            let blob = read(
                &Buffer {
                    len: out.blob_len,
                    reserved: 0,
                    ptr: out.blob_ptr,
                },
                1,
            )?;
            let context = self.context(out.context_fd)?;
            let blob = decode_record(&blob, context.bag)?;
            context.in_scope(&blob, crate::key_context::SCOPE_SIGN)?;
            let request = Request::new(
                out.id,
                crate::key_request::KeyRequest {
                    blob,
                    input: crate::key_request::Input::ContextSign(context.clone(), out.digest),
                    deadline_ns,
                },
            )?;
            let _active = self.begin(request.clone())?;
            let crate::key_request::Output::Signature(signature) =
                self.context_execute(&context, request)?
            else {
                return Err(EIO);
            };
            if signature.is_empty() || signature.len() > keys::SIG_MAX {
                return Err(EIO);
            }
            out.sig_len = signature.len() as u32;
            out.signature[..signature.len()].copy_from_slice(&signature);
            return UserSlice::new(user, 144).writer().write(&out);
        }
        let mut out: ContextDecrypt = UserSlice::new(user, 64).reader().read()?;
        let deadline_ns = deadline(out.timeout_ms)?;
        let blob = read(&out.blob, 1)?;
        let sealed = read(&out.sealed, SEALED_OVERHEAD)?;
        if sealed.len() > keys::SEALED_MAX
            || sealed[0] != UNCOMPRESSED_POINT
            || out.plain.reserved != 0
            || out.plain.len as usize > keys::HANDLE_MAX
        {
            return Err(EINVAL);
        }
        if (out.plain.len as usize) < sealed.len() - SEALED_OVERHEAD {
            return Err(ENOSPC);
        }
        let context = self.context(out.context_fd)?;
        let blob = decode_record(&blob, context.bag)?;
        context.in_scope(&blob, crate::key_context::SCOPE_DECRYPT)?;
        let request = Request::new(
            out.id,
            crate::key_request::KeyRequest {
                blob,
                input: crate::key_request::Input::ContextDecrypt(context.clone(), sealed),
                deadline_ns,
            },
        )?;
        let _active = self.begin(request.clone())?;
        let crate::key_request::Output::Plaintext(plain) =
            self.context_execute(&context, request)?
        else {
            return Err(EIO);
        };
        if plain.len() > out.plain.len as usize || plain.len() > keys::SECRET_MAX {
            return Err(EIO);
        }
        UserSlice::new(
            UserPtr::from_addr(out.plain.ptr as usize),
            out.plain.len as usize,
        )
        .writer()
        .write_slice(&plain)?;
        out.plain.len = plain.len() as u32;
        UserSlice::new(user, 64).writer().write(&out)
    }
}

/// A context file's ioctl.
///
/// # Safety
/// `pointer` is the foreign `Context` Arc the anonymous file holds; the file
/// reference the VFS holds for this call keeps it from being released.
unsafe extern "C" fn context_ioctl(pointer: *mut c_void, cmd: c_uint, arg: c_ulong) -> c_long {
    // SAFETY: live until `release_context`, which cannot run during this call.
    let borrowed = unsafe { <Arc<Context> as ForeignOwnable>::borrow(pointer) };
    let context: Arc<Context> = borrowed.into();
    let result = (|| {
        let _call = Call::enter(&context.sep)?;
        context.check_owner()?;
        let user = UserPtr::from_addr(arg as usize);
        if cmd == QUERY {
            let (phase, cleanup, reason) = context.query();
            return UserSlice::new(user, core::mem::size_of::<Query>()).writer().write(&Query {
                phase,
                cleanup,
                reason,
                activity_flags: context.sep.context_sensor_waiting(&context) as u32,
                reserved: [0; 2],
            });
        }
        if cmd == REVOKE {
            let request: Revoke = UserSlice::new(user, 8).reader().read()?;
            if request.reserved != 0 {
                return Err(EINVAL);
            }
            let until = deadline(request.timeout_ms)?;
            context.revoke(EKEYREVOKED);
            return context.wait_revoke(until);
        }
        if cmd == IOC_CANCEL {
            let request: Cancel = UserSlice::new(user, 8).reader().read()?;
            return context.cancel(request.request_id);
        }
        if cmd == AUTH_PASSWORD {
            return auth_password(&context, user);
        }
        if cmd == BIND {
            context.check_domain()?;
            let request: ContextBind = UserSlice::new(user, 24).reader().read()?;
            if request.reserved != 0 {
                return Err(EINVAL);
            }
            let record = decode_record(&read(&request.handle, 1)?, context.bag)?;
            return context.bind(record, request.ops);
        }
        if cmd != AUTH {
            return Err(ENOTTY);
        }
        context.check_domain()?;
        if context.sep.key_context_failed.load(Relaxed) {
            return Err(EIO);
        }
        let mut out: Authenticate = UserSlice::new(user, 24).reader().read()?;
        if out.id == 0 || out.reserved != 0 || out.outcome != 0 {
            return Err(EINVAL);
        }
        if out.method != METHOD_TOUCH {
            return Err(EOPNOTSUPP);
        }
        let request = Request::new(
            out.id,
            crate::key_request::KeyRequest {
                blob: KVec::new(),
                input: crate::key_request::Input::Authenticate(context.clone()),
                deadline_ns: deadline(out.timeout_ms)?,
            },
        )?;
        SepData::queue_key(context.sep.clone(), request.clone())?;
        let result = request
            .completion
            .wait_ready()
            .and_then(|()| context.claim(&request.completion));
        context.forget(&request.completion);
        let status = match result {
            Ok(crate::key_request::Output::Authenticated) => Ok(()),
            Ok(_) => Err(EIO),
            Err(error) => Err(error),
        };
        if let Err(error) = status {
            context.revoke(error);
        }
        out.outcome = match status {
            Ok(()) => OUTCOME_OK,
            Err(error) if error == EACCES => OUTCOME_NOT_MATCHED,
            _ => OUTCOME_FAILED,
        };
        if let Err(error) = UserSlice::new(user, 24).writer().write(&out) {
            context.revoke(error);
            return Err(error);
        }
        status
    })();
    match result {
        Ok(()) => 0,
        Err(error) => error.to_errno() as c_long,
    }
}

/// Holds an active SEP capture slot across synchronous password
/// authentication so `sleep_prepare()` drains it before `drain_key_contexts()`.
struct CaptureGuard<'a>(&'a SepData);

impl<'a> CaptureGuard<'a> {
    fn enter(sep: &'a SepData) -> Result<Self> {
        if sep.shutting_down.load(Relaxed) {
            return Err(ENODEV);
        }
        if !sep.capture_begin() {
            return Err(EBUSY);
        }
        let guard = Self(sep);
        if sep.shutting_down.load(Relaxed) {
            return Err(ENODEV);
        }
        Ok(guard)
    }
}

impl Drop for CaptureGuard<'_> {
    fn drop(&mut self) {
        self.0.capture_end();
    }
}

trait PasswordExecOps {
    type Credential<'a>
    where
        Self: 'a;

    fn check_ready(&self) -> Result;
    fn userbag_generation(&self, bag: crate::sks::DesignateUser) -> Option<u64>;
    fn key_context_for(
        &self,
        bag: crate::sks::DesignateUser,
        pw: &[u8],
    ) -> Result<(Self::Credential<'_>, i32)>;
    fn refresh_touch(&self, bag: crate::sks::DesignateUser, pw: &[u8], gen: Option<u64>);
}

fn run_password_auth<'a, E: PasswordExecOps>(
    exec: &'a E,
    bag: crate::sks::DesignateUser,
    pw: &[u8],
) -> Result<E::Credential<'a>> {
    exec.check_ready()?;
    // Before the password goes to the enclave: a lock after this
    // drops the Touch ID preparation made below.
    let gen = exec.userbag_generation(bag);
    let (credential, verify) = exec.key_context_for(bag, pw)?;
    if verify != 0 {
        return Err(EACCES);
    }
    // Re-check domain, sleep state, and request liveness before Touch ID
    // refresh; returning an error drops `credential` to dispose of the handle.
    exec.check_ready()?;
    // The password also renews this user's Touch ID, as a bag unlock does.
    exec.refresh_touch(bag, pw, gen);
    Ok(credential)
}

struct ContextPasswordExec<'a> {
    context: &'a Arc<Context>,
    request: &'a Arc<Request>,
}

impl PasswordExecOps for ContextPasswordExec<'_> {
    type Credential<'a>
        = crate::key_context::Credential
    where
        Self: 'a;

    fn check_ready(&self) -> Result {
        self.context.check_domain()?;
        if self.context.sep.key_context_failed.load(Relaxed) {
            return Err(EIO);
        }
        self.request.check_live()
    }

    fn userbag_generation(&self, bag: crate::sks::DesignateUser) -> Option<u64> {
        self.context.sep.userbag_generation(bag)
    }

    fn key_context_for(
        &self,
        bag: crate::sks::DesignateUser,
        pw: &[u8],
    ) -> Result<(Self::Credential<'_>, i32)> {
        let (handle, verify) = self.context.sep.key_context_for(
            -bag.special_handle().value(),
            Some((bag.special_handle(), pw)),
        )?;
        // Dropped on refusal: the credential deletes its context.
        Ok((
            crate::key_context::Credential::new(self.context.sep.clone(), handle),
            verify,
        ))
    }

    fn refresh_touch(&self, bag: crate::sks::DesignateUser, pw: &[u8], gen: Option<u64>) {
        self.context.sep.userbag_refresh_touch_13(bag, pw, gen);
    }
}

trait PasswordAuthOps {
    type Request;
    type Capture<'a>
    where
        Self: 'a;

    fn bag(&self) -> Option<u32>;
    fn new_request(&self, id: u64, deadline_ns: u64) -> Result<Self::Request>;
    fn begin_capture(&self) -> Result<Self::Capture<'_>>;
    fn authenticate(&self, request: &Self::Request) -> Result;
    fn execute_auth(
        &self,
        bag: crate::sks::DesignateUser,
        pw: &[u8],
        request: &Self::Request,
    ) -> Result;
    fn revoke(&self, reason: Error);
}

impl PasswordAuthOps for Arc<Context> {
    type Request = Arc<Request>;
    type Capture<'a> = CaptureGuard<'a>;

    fn bag(&self) -> Option<u32> {
        self.bag
    }

    fn new_request(&self, id: u64, deadline_ns: u64) -> Result<Self::Request> {
        Request::new(
            id,
            crate::key_request::KeyRequest {
                blob: KVec::new(),
                input: crate::key_request::Input::Authenticate(self.clone()),
                deadline_ns,
            },
        )
    }

    fn begin_capture(&self) -> Result<Self::Capture<'_>> {
        let capture = CaptureGuard::enter(&self.sep)?;
        self.check_domain()?;
        if self.sep.key_context_failed.load(Relaxed) {
            return Err(EIO);
        }
        Ok(capture)
    }

    fn authenticate(&self, request: &Self::Request) -> Result {
        Context::authenticate(self, request.id, &request.completion)
    }

    fn execute_auth(
        &self,
        bag: crate::sks::DesignateUser,
        pw: &[u8],
        request: &Self::Request,
    ) -> Result {
        let exec = ContextPasswordExec {
            context: self,
            request,
        };
        let made = run_password_auth(&exec, bag, pw);
        self.finish_auth(
            &request.completion,
            made.map(|credential| (credential, Ok(()))),
        );
        // Hardware work has finished; the capture guard stays held until
        // revocation is queued, so the result is deliverable at once.
        request.retire();
        let result = request
            .completion
            .wait_ready()
            .and_then(|()| self.claim(&request.completion));
        self.forget(&request.completion);
        match result {
            Ok(crate::key_request::Output::Authenticated) => Ok(()),
            Ok(_) => Err(EIO),
            Err(error) => Err(error),
        }
    }

    fn revoke(&self, reason: Error) {
        Context::revoke(self, reason);
    }
}

fn auth_password_req<O: PasswordAuthOps>(
    ops: &O,
    req: &mut AuthPassword,
    mut write_out: impl FnMut(&AuthPassword) -> Result,
) -> Result {
    let mut admitted = false;
    let status = {
        let mut capture = None;
        let status = (|| {
            if req.id == 0 || req.outcome != 0 {
                return Err(EINVAL);
            }
            let uid = ops.bag().ok_or(EOPNOTSUPP)?;
            let bag = keys::bag_user(uid)?;
            let deadline_ns = deadline(req.timeout_ms)?;
            let pw = keys::check_password(&req.password)?;
            let request = ops.new_request(req.id, deadline_ns)?;
            capture = Some(ops.begin_capture()?);
            ops.authenticate(&request)?;
            admitted = true;
            ops.execute_auth(bag, pw, &request)
        })();
        if admitted {
            if let Err(error) = status {
                ops.revoke(error);
            }
        }
        drop(capture);
        status
    };
    req.outcome = match status {
        Ok(()) => OUTCOME_OK,
        Err(error) if error == EACCES => OUTCOME_NOT_MATCHED,
        _ => OUTCOME_FAILED,
    };
    crate::image::wipe(&mut req.password.bytes);
    req.password.len = 0;
    if let Err(error) = write_out(req) {
        if admitted && status.is_ok() {
            ops.revoke(error);
        }
        return Err(error);
    }
    status
}

fn auth_password(context: &Arc<Context>, user: UserPtr) -> Result {
    context.check_domain()?;
    if context.sep.key_context_failed.load(Relaxed) {
        return Err(EIO);
    }
    let size = core::mem::size_of::<AuthPassword>();
    // `req` wipes the password when it drops, on every path.
    let mut req: AuthPassword = UserSlice::new(user, size).reader().read()?;
    auth_password_req(context, &mut req, |out| {
        UserSlice::new(user, size).writer().write(out)
    })
}

/// A context file's release.
///
/// # Safety
/// C passes the file's foreign `Context` Arc once, after every file call has
/// returned.
unsafe extern "C" fn release_context(pointer: *mut c_void) {
    // SAFETY: the foreign Arc the file held, given back exactly once.
    let context = unsafe { <Arc<Context> as ForeignOwnable>::from_foreign(pointer) };
    context.close();
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_key_context_auth_password)]
mod tests {
    use super::*;
    use crate::key_context_state::{Phase, State};
    use crate::key_request::RequestIds;
    use core::cell::RefCell;

    struct FakeInner {
        bag: Option<u32>,
        life: State,
        ids: RequestIds,
        new_request_err: Option<Error>,
        suspending: bool,
        shutting_down: bool,
        domain_err: Option<Error>,
        key_context_failed: bool,
        captures_running: u32,
        capture_begins: u32,
        capture_ends: u32,
        capture_held_on_authenticate: Option<bool>,
        capture_held_on_execute: Option<bool>,
        capture_held_on_revoke: Option<bool>,
        execute_result: Result,
        execute_calls: u32,
        revoke_calls: u32,
    }

    struct FakeAuthContext(RefCell<FakeInner>);

    struct FakeCapture<'a>(&'a RefCell<FakeInner>);

    impl Drop for FakeCapture<'_> {
        fn drop(&mut self) {
            let mut inner = self.0.borrow_mut();
            inner.captures_running -= 1;
            inner.capture_ends += 1;
        }
    }

    impl FakeAuthContext {
        fn new(bag: Option<u32>) -> Self {
            Self(RefCell::new(FakeInner {
                bag,
                life: State::new(),
                ids: RequestIds::new(),
                new_request_err: None,
                suspending: false,
                shutting_down: false,
                domain_err: None,
                key_context_failed: false,
                captures_running: 0,
                capture_begins: 0,
                capture_ends: 0,
                capture_held_on_authenticate: None,
                capture_held_on_execute: None,
                capture_held_on_revoke: None,
                execute_result: Ok(()),
                execute_calls: 0,
                revoke_calls: 0,
            }))
        }
    }

    impl PasswordAuthOps for FakeAuthContext {
        type Request = u64;
        type Capture<'a> = FakeCapture<'a>;

        fn bag(&self) -> Option<u32> {
            self.0.borrow().bag
        }

        fn new_request(&self, id: u64, _deadline_ns: u64) -> Result<Self::Request> {
            if let Some(error) = self.0.borrow_mut().new_request_err.take() {
                return Err(error);
            }
            Ok(id)
        }

        fn begin_capture(&self) -> Result<Self::Capture<'_>> {
            let (domain_err, failed) = {
                let mut inner = self.0.borrow_mut();
                if inner.shutting_down {
                    return Err(ENODEV);
                }
                if inner.suspending {
                    return Err(EBUSY);
                }
                inner.captures_running += 1;
                inner.capture_begins += 1;
                (inner.domain_err, inner.key_context_failed)
            };
            let capture = FakeCapture(&self.0);
            if let Some(error) = domain_err {
                return Err(error);
            }
            if failed {
                return Err(EIO);
            }
            Ok(capture)
        }

        fn authenticate(&self, request: &Self::Request) -> Result {
            let mut inner = self.0.borrow_mut();
            inner.capture_held_on_authenticate = Some(inner.captures_running > 0);
            inner.ids.check(*request)?;
            inner.life.authenticate()?;
            inner.ids.admit(*request)
        }

        fn execute_auth(
            &self,
            _bag: crate::sks::DesignateUser,
            _pw: &[u8],
            _request: &Self::Request,
        ) -> Result {
            let mut inner = self.0.borrow_mut();
            inner.capture_held_on_execute = Some(inner.captures_running > 0);
            inner.execute_calls += 1;
            let result = inner.execute_result;
            let _ = inner.life.authenticated(result);
            result
        }

        fn revoke(&self, reason: Error) {
            let mut inner = self.0.borrow_mut();
            inner.capture_held_on_revoke = Some(inner.captures_running > 0);
            inner.revoke_calls += 1;
            inner.life.revoke(reason);
        }
    }

    fn make_req(id: u64, pw: &[u8]) -> AuthPassword {
        let mut bytes = [0u8; keys::PASSWORD_MAX];
        let copy = pw.len().min(keys::PASSWORD_MAX);
        bytes[..copy].copy_from_slice(&pw[..copy]);
        AuthPassword {
            id,
            timeout_ms: 1000,
            outcome: 0,
            password: keys::Password {
                len: pw.len() as u32,
                reserved: 0,
                bytes,
            },
        }
    }

    fn assert_wiped(out: &AuthPassword, expected_outcome: u32) {
        assert_eq!(out.outcome, expected_outcome);
        assert_eq!(out.password.len, 0);
        assert!(out.password.bytes.iter().all(|&b| b == 0));
    }

    #[test]
    fn invalid_password_leaves_new_context_usable() {
        let ctx = FakeAuthContext::new(Some(1000));
        let mut writes = 0u32;

        // Empty password: EINVAL, wipes caller buffer, context stays New.
        let mut empty = make_req(1, b"");
        empty.password.bytes[0] = b'z';
        assert_eq!(
            auth_password_req(&ctx, &mut empty, |out| {
                writes += 1;
                assert_wiped(out, OUTCOME_FAILED);
                Ok(())
            }),
            Err(EINVAL)
        );
        // Oversized password length.
        let mut too_long = make_req(2, b"x");
        too_long.password.len = (keys::PASSWORD_MAX + 1) as u32;
        assert_eq!(
            auth_password_req(&ctx, &mut too_long, |out| {
                writes += 1;
                assert_wiped(out, OUTCOME_FAILED);
                Ok(())
            }),
            Err(EINVAL)
        );
        // Non-zero password reserved field.
        let mut bad_res = make_req(3, b"secret");
        bad_res.password.reserved = 1;
        assert_eq!(
            auth_password_req(&ctx, &mut bad_res, |out| {
                writes += 1;
                assert_wiped(out, OUTCOME_FAILED);
                Ok(())
            }),
            Err(EINVAL)
        );

        {
            let inner = ctx.0.borrow();
            assert!(inner.life.phase == Phase::New);
            assert_eq!(inner.life.reason, None);
            assert_eq!(inner.execute_calls, 0);
            assert_eq!(inner.revoke_calls, 0);
        }
        assert_eq!(writes, 3);

        // Subsequent valid password succeeds on the same context and wipes its copy.
        let mut valid = make_req(4, b"correct-horse");
        assert_eq!(
            auth_password_req(&ctx, &mut valid, |out| {
                writes += 1;
                assert_wiped(out, OUTCOME_OK);
                Ok(())
            }),
            Ok(())
        );
        assert_eq!(writes, 4);
        let inner = ctx.0.borrow();
        assert!(inner.life.phase == Phase::Authorized);
        assert_eq!(inner.life.reason, None);
        assert_eq!(inner.execute_calls, 1);
        assert_eq!(inner.revoke_calls, 0);
    }

    #[test]
    fn request_alloc_and_cancel_ahead_errors_do_not_revoke_new_context() {
        let ctx = FakeAuthContext::new(Some(1000));
        let mut writes = 0u32;

        ctx.0.borrow_mut().new_request_err = Some(ENOMEM);
        let mut oom_req = make_req(1, b"pass");
        assert_eq!(
            auth_password_req(&ctx, &mut oom_req, |out| {
                writes += 1;
                assert_wiped(out, OUTCOME_FAILED);
                Ok(())
            }),
            Err(ENOMEM)
        );
        assert!(ctx.0.borrow().life.phase == Phase::New);
        assert_eq!(ctx.0.borrow().revoke_calls, 0);

        assert_eq!(ctx.0.borrow_mut().ids.cancel_ahead(5), Ok(true));
        let mut canceled_req = make_req(5, b"pass");
        assert_eq!(
            auth_password_req(&ctx, &mut canceled_req, |out| {
                writes += 1;
                assert_wiped(out, OUTCOME_FAILED);
                Ok(())
            }),
            Err(ECANCELED)
        );
        assert!(ctx.0.borrow().life.phase == Phase::New);
        assert_eq!(ctx.0.borrow().revoke_calls, 0);
        assert_eq!(writes, 2);

        let mut next_req = make_req(6, b"pass");
        assert_eq!(
            auth_password_req(&ctx, &mut next_req, |out| {
                writes += 1;
                assert_wiped(out, OUTCOME_OK);
                Ok(())
            }),
            Ok(())
        );
        assert_eq!(writes, 3);
        assert!(ctx.0.borrow().life.phase == Phase::Authorized);
    }

    #[test]
    fn repeat_auth_password_does_not_revoke_authorized_context() {
        let ctx = FakeAuthContext::new(Some(1000));
        let mut first = make_req(1, b"pass");
        assert_eq!(auth_password_req(&ctx, &mut first, |_| Ok(())), Ok(()));
        assert!(ctx.0.borrow().life.phase == Phase::Authorized);

        let mut writes = 0u32;
        // Repeat with rising id and valid password -> EKEYREVOKED, wipes buffer, stays Authorized.
        let mut second = make_req(2, b"pass");
        assert_eq!(
            auth_password_req(&ctx, &mut second, |out| {
                writes += 1;
                assert_wiped(out, OUTCOME_FAILED);
                Ok(())
            }),
            Err(EKEYREVOKED)
        );
        // Repeat with reused id -> EINVAL, wipes buffer, stays Authorized.
        let mut dup_id = make_req(1, b"pass");
        assert_eq!(
            auth_password_req(&ctx, &mut dup_id, |out| {
                writes += 1;
                assert_wiped(out, OUTCOME_FAILED);
                Ok(())
            }),
            Err(EINVAL)
        );
        // Repeat with empty password -> EINVAL, wipes buffer, stays Authorized.
        let mut bad_pw = make_req(3, b"");
        assert_eq!(
            auth_password_req(&ctx, &mut bad_pw, |out| {
                writes += 1;
                assert_wiped(out, OUTCOME_FAILED);
                Ok(())
            }),
            Err(EINVAL)
        );

        let inner = ctx.0.borrow();
        assert!(inner.life.phase == Phase::Authorized);
        assert_eq!(inner.life.reason, None);
        assert_eq!(inner.execute_calls, 1);
        assert_eq!(inner.revoke_calls, 0);
        assert_eq!(writes, 3);
    }

    #[test]
    fn concurrent_auth_password_does_not_revoke_authenticating_context() {
        let ctx = FakeAuthContext::new(Some(1000));
        {
            let mut inner = ctx.0.borrow_mut();
            assert_eq!(inner.ids.admit(1), Ok(()));
            assert_eq!(inner.life.authenticate(), Ok(()));
        }

        let mut writes = 0u32;
        let mut second = make_req(2, b"pass");
        assert_eq!(
            auth_password_req(&ctx, &mut second, |out| {
                writes += 1;
                assert_wiped(out, OUTCOME_FAILED);
                Ok(())
            }),
            Err(EKEYREVOKED)
        );

        let inner = ctx.0.borrow();
        assert!(inner.life.phase == Phase::Authenticating);
        assert_eq!(inner.life.reason, None);
        assert_eq!(inner.execute_calls, 0);
        assert_eq!(inner.revoke_calls, 0);
        assert_eq!(writes, 1);
    }

    #[test]
    fn pre_admission_copyout_error_does_not_revoke_context() {
        // Copyout failure on a pre-admission error keeps a New context usable.
        let ctx = FakeAuthContext::new(Some(1000));
        assert_eq!(ctx.0.borrow_mut().ids.cancel_ahead(5), Ok(true));
        let mut canceled_req = make_req(5, b"secret");
        assert_eq!(
            auth_password_req(&ctx, &mut canceled_req, |out| {
                assert_wiped(out, OUTCOME_FAILED);
                Err(EFAULT)
            }),
            Err(EFAULT)
        );
        {
            let inner = ctx.0.borrow();
            assert!(inner.life.phase == Phase::New);
            assert_eq!(inner.life.reason, None);
            assert_eq!(inner.revoke_calls, 0);
        }

        // Early header/bag/timeout errors also wipe and copyout without revoking.
        let mut bad_id = make_req(0, b"secret");
        let mut writes = 0u32;
        assert_eq!(
            auth_password_req(&ctx, &mut bad_id, |out| {
                writes += 1;
                assert_wiped(out, OUTCOME_FAILED);
                Ok(())
            }),
            Err(EINVAL)
        );
        assert_eq!(writes, 1);
        assert!(ctx.0.borrow().life.phase == Phase::New);
        assert_eq!(ctx.0.borrow().revoke_calls, 0);

        let no_bag = FakeAuthContext::new(None);
        let mut no_bag_req = make_req(1, b"secret");
        assert_eq!(
            auth_password_req(&no_bag, &mut no_bag_req, |out| {
                writes += 1;
                assert_wiped(out, OUTCOME_FAILED);
                Ok(())
            }),
            Err(EOPNOTSUPP)
        );
        assert_eq!(writes, 2);
        assert!(no_bag.0.borrow().life.phase == Phase::New);
        assert_eq!(no_bag.0.borrow().revoke_calls, 0);

        // Authorize the New context, then verify pre-admission copyout failure leaves it intact.
        let mut valid = make_req(6, b"pass");
        assert_eq!(auth_password_req(&ctx, &mut valid, |_| Ok(())), Ok(()));
        assert!(ctx.0.borrow().life.phase == Phase::Authorized);

        let mut repeat = make_req(7, b"secret");
        assert_eq!(
            auth_password_req(&ctx, &mut repeat, |out| {
                assert_wiped(out, OUTCOME_FAILED);
                Err(EFAULT)
            }),
            Err(EFAULT)
        );
        let inner = ctx.0.borrow();
        assert!(inner.life.phase == Phase::Authorized);
        assert_eq!(inner.life.reason, None);
        assert_eq!(inner.revoke_calls, 0);
    }

    #[test]
    fn enclave_rejection_revokes_and_reports_outcome() {
        let ctx = FakeAuthContext::new(Some(1000));
        ctx.0.borrow_mut().execute_result = Err(EACCES);
        let mut req = make_req(1, b"wrong");
        let mut out_outcome = u32::MAX;

        assert_eq!(
            auth_password_req(&ctx, &mut req, |out| {
                out_outcome = out.outcome;
                assert_wiped(out, OUTCOME_NOT_MATCHED);
                Ok(())
            }),
            Err(EACCES)
        );
        assert_eq!(out_outcome, OUTCOME_NOT_MATCHED);
        {
            let inner = ctx.0.borrow();
            assert!(inner.life.phase == Phase::Revoking);
            assert_eq!(inner.life.reason, Some(EACCES));
            assert_eq!(inner.revoke_calls, 1);
        }

        let ctx_io = FakeAuthContext::new(Some(1000));
        ctx_io.0.borrow_mut().execute_result = Err(EIO);
        let mut req_io = make_req(1, b"pass");
        assert_eq!(
            auth_password_req(&ctx_io, &mut req_io, |out| {
                out_outcome = out.outcome;
                assert_wiped(out, OUTCOME_FAILED);
                Ok(())
            }),
            Err(EIO)
        );
        assert_eq!(out_outcome, OUTCOME_FAILED);
        assert!(ctx_io.0.borrow().life.phase == Phase::Revoking);
        assert_eq!(ctx_io.0.borrow().life.reason, Some(EIO));

        // Copyout failure after an enclave error does not double-revoke or clobber reason.
        let ctx_fault = FakeAuthContext::new(Some(1000));
        ctx_fault.0.borrow_mut().execute_result = Err(EACCES);
        let mut req_fault = make_req(1, b"wrong");
        assert_eq!(
            auth_password_req(&ctx_fault, &mut req_fault, |out| {
                assert_wiped(out, OUTCOME_NOT_MATCHED);
                Err(EFAULT)
            }),
            Err(EFAULT)
        );
        let inner = ctx_fault.0.borrow();
        assert!(inner.life.phase == Phase::Revoking);
        assert_eq!(inner.life.reason, Some(EACCES));
        assert_eq!(inner.revoke_calls, 1);
    }

    #[test]
    fn copyout_error_revokes_after_authenticated() {
        let ctx = FakeAuthContext::new(Some(1000));
        let mut req = make_req(1, b"pass");

        assert_eq!(
            auth_password_req(&ctx, &mut req, |out| {
                assert_wiped(out, OUTCOME_OK);
                Err(EFAULT)
            }),
            Err(EFAULT)
        );
        let inner = ctx.0.borrow();
        assert!(inner.life.phase == Phase::Revoking);
        assert_eq!(inner.life.reason, Some(EFAULT));
        assert_eq!(inner.revoke_calls, 1);
    }

    #[test]
    fn capture_gate_rejects_sleep_and_shutdown_with_password_wipe() {
        let ctx = FakeAuthContext::new(Some(1000));
        let mut writes = 0u32;

        // Suspending refuses pre-admission with EBUSY, wipes password, leaves New usable.
        ctx.0.borrow_mut().suspending = true;
        let mut req = make_req(1, b"secret");
        assert_eq!(
            auth_password_req(&ctx, &mut req, |out| {
                writes += 1;
                assert_eq!(ctx.0.borrow().captures_running, 0);
                assert_wiped(out, OUTCOME_FAILED);
                Ok(())
            }),
            Err(EBUSY)
        );
        {
            let inner = ctx.0.borrow();
            assert!(inner.life.phase == Phase::New);
            assert_eq!(inner.capture_begins, 0);
            assert_eq!(inner.capture_ends, 0);
            assert_eq!(inner.execute_calls, 0);
            assert_eq!(inner.revoke_calls, 0);
        }

        // Shutting down refuses pre-admission with ENODEV, wipes password.
        {
            let mut inner = ctx.0.borrow_mut();
            inner.suspending = false;
            inner.shutting_down = true;
        }
        let mut req = make_req(1, b"secret");
        assert_eq!(
            auth_password_req(&ctx, &mut req, |out| {
                writes += 1;
                assert_eq!(ctx.0.borrow().captures_running, 0);
                assert_wiped(out, OUTCOME_FAILED);
                Ok(())
            }),
            Err(ENODEV)
        );
        assert_eq!(ctx.0.borrow().capture_begins, 0);

        // Domain loss or latched failure after capture_begin releases the guard before copyout.
        {
            let mut inner = ctx.0.borrow_mut();
            inner.shutting_down = false;
            inner.domain_err = Some(ENODEV);
        }
        let mut req = make_req(1, b"secret");
        assert_eq!(
            auth_password_req(&ctx, &mut req, |out| {
                writes += 1;
                assert_eq!(ctx.0.borrow().captures_running, 0);
                assert_wiped(out, OUTCOME_FAILED);
                Ok(())
            }),
            Err(ENODEV)
        );
        {
            let inner = ctx.0.borrow();
            assert!(inner.life.phase == Phase::New);
            assert_eq!(inner.captures_running, 0);
            assert_eq!(inner.capture_begins, 1);
            assert_eq!(inner.capture_ends, 1);
            assert_eq!(inner.revoke_calls, 0);
        }

        {
            let mut inner = ctx.0.borrow_mut();
            inner.domain_err = None;
            inner.key_context_failed = true;
        }
        let mut req = make_req(1, b"secret");
        assert_eq!(
            auth_password_req(&ctx, &mut req, |out| {
                writes += 1;
                assert_eq!(ctx.0.borrow().captures_running, 0);
                assert_wiped(out, OUTCOME_FAILED);
                Ok(())
            }),
            Err(EIO)
        );
        assert_eq!(ctx.0.borrow().capture_begins, 2);
        assert_eq!(ctx.0.borrow().capture_ends, 2);

        // Once awake and healthy, the same New context authenticates while holding
        // the capture guard and drops it before copyout.
        ctx.0.borrow_mut().key_context_failed = false;
        let mut req = make_req(1, b"secret");
        assert_eq!(
            auth_password_req(&ctx, &mut req, |out| {
                writes += 1;
                assert_eq!(ctx.0.borrow().captures_running, 0);
                assert_wiped(out, OUTCOME_OK);
                Ok(())
            }),
            Ok(())
        );
        {
            let inner = ctx.0.borrow();
            assert!(inner.life.phase == Phase::Authorized);
            assert_eq!(inner.captures_running, 0);
            assert_eq!(inner.capture_begins, 3);
            assert_eq!(inner.capture_ends, 3);
            assert_eq!(inner.capture_held_on_authenticate, Some(true));
            assert_eq!(inner.capture_held_on_execute, Some(true));
            assert_eq!(inner.revoke_calls, 0);
        }
        assert_eq!(writes, 5);

        // Post-admission error revokes while capture is still held and drops before copyout.
        let ctx_err = FakeAuthContext::new(Some(1000));
        ctx_err.0.borrow_mut().execute_result = Err(EACCES);
        let mut req_err = make_req(1, b"wrong");
        assert_eq!(
            auth_password_req(&ctx_err, &mut req_err, |out| {
                assert_eq!(ctx_err.0.borrow().captures_running, 0);
                assert_wiped(out, OUTCOME_NOT_MATCHED);
                Ok(())
            }),
            Err(EACCES)
        );
        let inner = ctx_err.0.borrow();
        assert_eq!(inner.captures_running, 0);
        assert_eq!(inner.capture_begins, 1);
        assert_eq!(inner.capture_ends, 1);
        assert_eq!(inner.capture_held_on_revoke, Some(true));
    }

    struct FakeExecInner {
        pre_ready: Result,
        post_ready: Result,
        generation: Option<u64>,
        key_context_err: Option<Error>,
        verify_status: i32,
        check_calls: u32,
        key_context_calls: u32,
        refresh_calls: u32,
        last_refresh_gen: Option<u64>,
        cred_drops: u32,
    }

    struct FakeExec(RefCell<FakeExecInner>);

    struct FakeCredential<'a>(&'a RefCell<FakeExecInner>);

    impl Drop for FakeCredential<'_> {
        fn drop(&mut self) {
            self.0.borrow_mut().cred_drops += 1;
        }
    }

    impl FakeExec {
        fn new() -> Self {
            Self(RefCell::new(FakeExecInner {
                pre_ready: Ok(()),
                post_ready: Ok(()),
                generation: Some(42),
                key_context_err: None,
                verify_status: 0,
                check_calls: 0,
                key_context_calls: 0,
                refresh_calls: 0,
                last_refresh_gen: None,
                cred_drops: 0,
            }))
        }
    }

    impl PasswordExecOps for FakeExec {
        type Credential<'a> = FakeCredential<'a>;

        fn check_ready(&self) -> Result {
            let mut inner = self.0.borrow_mut();
            inner.check_calls += 1;
            if inner.check_calls == 1 {
                inner.pre_ready
            } else {
                inner.post_ready
            }
        }

        fn userbag_generation(&self, _bag: crate::sks::DesignateUser) -> Option<u64> {
            self.0.borrow().generation
        }

        fn key_context_for(
            &self,
            _bag: crate::sks::DesignateUser,
            _pw: &[u8],
        ) -> Result<(Self::Credential<'_>, i32)> {
            let verify = {
                let mut inner = self.0.borrow_mut();
                inner.key_context_calls += 1;
                if let Some(error) = inner.key_context_err {
                    return Err(error);
                }
                inner.verify_status
            };
            Ok((FakeCredential(&self.0), verify))
        }

        fn refresh_touch(&self, _bag: crate::sks::DesignateUser, _pw: &[u8], gen: Option<u64>) {
            let mut inner = self.0.borrow_mut();
            inner.refresh_calls += 1;
            inner.last_refresh_gen = gen;
        }
    }

    #[test]
    fn run_password_auth_skips_rpc_when_sleeping_or_cancelled_before_enclave() {
        let bag = keys::bag_user(1000).unwrap();
        for error in [ENODEV, EIO, ECANCELED, ETIMEDOUT] {
            let exec = FakeExec::new();
            exec.0.borrow_mut().pre_ready = Err(error);
            assert_eq!(run_password_auth(&exec, bag, b"secret").err(), Some(error));
            let inner = exec.0.borrow();
            assert_eq!(inner.check_calls, 1);
            assert_eq!(inner.key_context_calls, 0);
            assert_eq!(inner.refresh_calls, 0);
            assert_eq!(inner.cred_drops, 0);
        }
    }

    #[test]
    fn run_password_auth_skips_refresh_and_drops_credential_on_error_sleep_or_cancel() {
        let bag = keys::bag_user(1000).unwrap();

        // Enclave RPC error skips refresh.
        let rpc_err = FakeExec::new();
        rpc_err.0.borrow_mut().key_context_err = Some(EIO);
        assert_eq!(run_password_auth(&rpc_err, bag, b"secret").err(), Some(EIO));
        {
            let inner = rpc_err.0.borrow();
            assert_eq!(inner.check_calls, 1);
            assert_eq!(inner.key_context_calls, 1);
            assert_eq!(inner.refresh_calls, 0);
            assert_eq!(inner.cred_drops, 0);
        }

        // Wrong password (verify != 0) drops credential and skips refresh.
        let bad_pw = FakeExec::new();
        bad_pw.0.borrow_mut().verify_status = 1;
        assert_eq!(
            run_password_auth(&bad_pw, bag, b"wrong").err(),
            Some(EACCES)
        );
        {
            let inner = bad_pw.0.borrow();
            assert_eq!(inner.check_calls, 1);
            assert_eq!(inner.key_context_calls, 1);
            assert_eq!(inner.refresh_calls, 0);
            assert_eq!(inner.cred_drops, 1);
        }

        // Suspend, latched failure, cancel, or timeout racing with key_context_for
        // drops the new credential and skips userbag_refresh_touch_13().
        for error in [ENODEV, EIO, ECANCELED, ETIMEDOUT] {
            let exec = FakeExec::new();
            exec.0.borrow_mut().post_ready = Err(error);
            assert_eq!(run_password_auth(&exec, bag, b"secret").err(), Some(error));
            let inner = exec.0.borrow();
            assert_eq!(inner.check_calls, 2);
            assert_eq!(inner.key_context_calls, 1);
            assert_eq!(inner.refresh_calls, 0);
            assert_eq!(inner.cred_drops, 1);
        }

        // Healthy live auth invokes refresh once and hands back the credential.
        let ok = FakeExec::new();
        let cred = run_password_auth(&ok, bag, b"secret").unwrap();
        {
            let inner = ok.0.borrow();
            assert_eq!(inner.check_calls, 2);
            assert_eq!(inner.key_context_calls, 1);
            assert_eq!(inner.refresh_calls, 1);
            assert_eq!(inner.last_refresh_gen, Some(42));
            assert_eq!(inner.cred_drops, 0);
        }
        drop(cred);
        assert_eq!(ok.0.borrow().cred_drops, 1);
    }
}
