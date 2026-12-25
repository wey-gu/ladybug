use cxx::UniquePtr;
use std::cell::UnsafeCell;
use std::fmt;
use std::path::Path;

use crate::error::Error;
use crate::ffi::ffi;

enum RecoveryCallbackFailure {
    AdmissionFailed,
    AdmissionPanicked,
    RecoveryFailed,
    RecoveryPanicked,
}

/// Native observations after identity/header checks and complete record checksums.
/// Excluded suffixes can contain acknowledged writes; no lossless claim is implied.
#[derive(Clone, Debug, Eq, PartialEq)]
pub struct VerifiedWalPrefix {
    pub commit_end: u64,
    pub transaction_count: u64,
    pub failed_record_start: u64,
    pub wal_size: u64,
    pub stop_reason: WalPrefixStopReason,
    pub zero_suffix: bool,
    pub prefix_sha256: String,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum WalPrefixStopReason {
    InvalidRecordType,
    ChecksumMismatch,
    UnexpectedEof,
    InvalidTransaction,
    /// A record began with a valid type but its body could not be decoded.
    UndecodableRecord,
}

/// Recovery callbacks must preserve full evidence before publishing either action.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
#[repr(u8)]
pub enum WalRecoveryAction {
    Decline = 0,
    Isolate = 1,
    VerifiedPrefix = 2,
}

/// Borrowed read-only access to the main file through its retained native lock.
/// Available only inside a synchronous malformed-WAL recovery callback.
pub struct WalRecoverySnapshot<'a> {
    native: &'a ffi::WalRecoveryContext,
}

impl WalRecoverySnapshot<'_> {
    /// Available only for checksummed, identity-admitted malformed WAL.
    pub fn verified_prefix(&self) -> Option<VerifiedWalPrefix> {
        if !self.native.has_verified_prefix() {
            return None;
        }
        let stop_reason = match self.native.prefix_stop_reason() {
            1 => WalPrefixStopReason::InvalidRecordType,
            2 => WalPrefixStopReason::ChecksumMismatch,
            3 => WalPrefixStopReason::UnexpectedEof,
            5 => WalPrefixStopReason::InvalidTransaction,
            6 => WalPrefixStopReason::UndecodableRecord,
            _ => return None,
        };
        Some(VerifiedWalPrefix {
            commit_end: self.native.prefix_commit_end(),
            transaction_count: self.native.prefix_transaction_count(),
            failed_record_start: self.native.prefix_failed_record_start(),
            wal_size: self.native.prefix_wal_size(),
            stop_reason,
            zero_suffix: self.native.prefix_zero_suffix(),
            prefix_sha256: self.native.prefix_sha256(),
        })
    }

    /// Available bytes on the retained main file volume; failure is not zero.
    pub fn available_space(&self) -> Result<u64, Error> {
        Ok(self.native.available_space()?)
    }

    pub fn main_size(&self) -> u64 {
        self.native.main_size()
    }

    pub fn main_identity(&self) -> Result<String, Error> {
        self.native.main_identity().map_err(Error::from)
    }

    pub fn owns_named_main(&self) -> bool {
        self.native.owns_named_main()
    }

    pub fn read_main(&self, offset: u64, buffer: &mut [u8]) -> Result<(), Error> {
        self.native.read_main(offset, buffer).map_err(Error::from)
    }
}

/// The Database class is the main class of `LbugDB`. It manages all database components.
pub struct Database {
    pub(crate) db: UnsafeCell<UniquePtr<ffi::Database>>,
    observer: crate::observer::ObserverSlot,
}

/// Distinguish deterministic catalog limitations from operational failures
/// without interpreting engine exception text.
#[derive(Debug)]
pub enum OfflineRebuildError {
    UnsupportedCatalog,
    Engine(Error),
}

impl From<Error> for OfflineRebuildError {
    fn from(error: Error) -> Self {
        Self::Engine(error)
    }
}

impl fmt::Display for OfflineRebuildError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::UnsupportedCatalog => {
                f.write_str("Graph has unexported catalog objects; offline rebuild refuses them")
            }
            Self::Engine(error) => fmt::Display::fmt(error, f),
        }
    }
}

impl std::error::Error for OfflineRebuildError {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        match self {
            Self::UnsupportedCatalog => None,
            Self::Engine(error) => Some(error),
        }
    }
}

/// An engine-owned complete snapshot of user sequences, including SERIAL
/// allocation state and parent flags, plus the native type inventory used to
/// refuse unexported objects. It can only be obtained from a read-only database;
/// there is no external constructor or deserializer.
pub struct SequenceCatalogSnapshot {
    native: UniquePtr<ffi::SequenceCatalogSnapshot>,
}

impl PartialEq for SequenceCatalogSnapshot {
    fn eq(&self, other: &Self) -> bool {
        self.native.equals(&other.native)
    }
}
impl Eq for SequenceCatalogSnapshot {}

impl fmt::Debug for SequenceCatalogSnapshot {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("SequenceCatalogSnapshot")
            .finish_non_exhaustive()
    }
}

unsafe impl Send for Database {}
unsafe impl Sync for Database {}

#[derive(Clone, Debug)]
/// Configuration options for the database.
pub struct SystemConfig {
    /// Max size of the buffer pool in bytes
    ///
    /// The larger the buffer pool, the more data from the database files is kept in memory,
    /// reducing the amount of File I/O.
    ///
    /// Defaults to an auto-detected size
    buffer_pool_size: u64,
    /// The maximum number of threads to use when executing queries
    /// Defaults to auto-detect from the number of processors
    max_num_threads: u64,
    /// When true, new columns will be compressed if possible
    /// Defaults to true
    enable_compression: bool,
    /// Whether or not the database can be written to from this instance
    /// Defaults to not read-only
    read_only: bool,
    /// The maximum size of the database. Defaults to 8TB
    max_db_size: u64,
    /// If true, the database will automatically checkpoint when the size of the WAL file exceeds the checkpoint threshold.
    auto_checkpoint: bool,
    /// The threshold of the WAL file size in bytes. When the size of the WAL file exceeds this threshold, the database will checkpoint if autoCheckpoint is true.
    checkpoint_threshold: i64,
    /// If true, any WAL replaying failure when loading the database will throw an error. Otherwise, Lbug will silently ignore the failure and replay up to where the error occured.
    throw_on_wal_replay_failure: bool,
    /// If true, the database will use checksums to detect corruption in the WAL file.
    enable_checksums: bool,
}

#[cfg(test)]
pub(crate) const SYSTEM_CONFIG_FOR_TESTS: SystemConfig = SystemConfig {
    buffer_pool_size: 0,
    max_num_threads: 0,
    enable_compression: true,
    read_only: false,
    // Use a smaller max DB size since these tests don't need a large DB and it limits the number of
    // databases which can be open in a single process
    max_db_size: 16 * 1024 * 1024 * 1024,
    auto_checkpoint: true,
    checkpoint_threshold: -1_i64,
    throw_on_wal_replay_failure: true,
    enable_checksums: true,
};

impl Default for SystemConfig {
    fn default() -> SystemConfig {
        SystemConfig {
            buffer_pool_size: 0,
            max_num_threads: 0,
            enable_compression: true,
            read_only: false,
            // This is a little weird, but it's a temporary interface
            max_db_size: u64::from(u32::MAX),
            auto_checkpoint: true,
            checkpoint_threshold: -1_i64,
            throw_on_wal_replay_failure: true,
            enable_checksums: true,
        }
    }
}

impl SystemConfig {
    pub fn buffer_pool_size(mut self, buffer_pool_size: u64) -> Self {
        self.buffer_pool_size = buffer_pool_size;
        self
    }
    pub fn max_num_threads(mut self, max_num_threads: u64) -> Self {
        self.max_num_threads = max_num_threads;
        self
    }
    pub fn enable_compression(mut self, enable_compression: bool) -> Self {
        self.enable_compression = enable_compression;
        self
    }
    pub fn read_only(mut self, read_only: bool) -> Self {
        self.read_only = read_only;
        self
    }
    pub fn max_db_size(mut self, max_db_size: u64) -> Self {
        self.max_db_size = max_db_size;
        self
    }
    pub fn auto_checkpoint(mut self, auto_checkpoint: bool) -> Self {
        self.auto_checkpoint = auto_checkpoint;
        self
    }
    pub fn checkpoint_threshold(mut self, checkpoint_threshold: i64) -> Self {
        self.checkpoint_threshold = checkpoint_threshold;
        self
    }
    pub fn throw_on_wal_replay_failure(mut self, throw_on_wal_replay_failure: bool) -> Self {
        self.throw_on_wal_replay_failure = throw_on_wal_replay_failure;
        self
    }
    pub fn enable_checksums(mut self, enable_checksums: bool) -> Self {
        self.enable_checksums = enable_checksums;
        self
    }
}

pub(crate) const IN_MEMORY_DB_NAME: &str = ":memory:";

impl Database {
    /// Register (or with `None`, remove) the observer called after every
    /// successful statement on this database's connections. See
    /// [`crate::StatementObserver`].
    pub fn set_statement_observer(
        &self,
        observer: Option<std::sync::Arc<dyn crate::StatementObserver>>,
    ) {
        *self
            .observer
            .write()
            .unwrap_or_else(std::sync::PoisonError::into_inner) = observer;
    }

    pub(crate) fn statement_observer(
        &self,
    ) -> Option<std::sync::Arc<dyn crate::StatementObserver>> {
        self.observer
            .read()
            .unwrap_or_else(std::sync::PoisonError::into_inner)
            .clone()
    }

    /// Creates a database object
    ///
    /// # Arguments:
    /// * `path`: Path of the database. If the database does not already exist, it will be created.
    ///   If the path is empty, or equal to `:memory:`, the database will be created in-memory.
    /// * `config`: Database configuration to use
    pub fn new<P: AsRef<Path>>(path: P, config: SystemConfig) -> Result<Self, Error> {
        Ok(Database {
            db: UnsafeCell::new(ffi::new_database(
                ffi::StringView::new(&path.as_ref().display().to_string()),
                config.buffer_pool_size,
                config.max_num_threads,
                config.enable_compression,
                config.read_only,
                config.max_db_size,
                config.auto_checkpoint,
                config.checkpoint_threshold,
                config.throw_on_wal_replay_failure,
                config.enable_checksums,
            )?),
            observer: std::sync::RwLock::default(),
        })
    }

    /// Snapshot complete sequence state from an exclusively borrowed read-only
    /// database. Any Rust connections must be closed before taking this borrow.
    /// This capability requires the bundled engine.
    pub fn sequence_catalog_snapshot(
        &mut self,
    ) -> Result<SequenceCatalogSnapshot, OfflineRebuildError> {
        let native =
            ffi::database_sequence_catalog(self.db.get_mut().pin_mut()).map_err(Error::from)?;
        if native.is_null() {
            return Err(OfflineRebuildError::UnsupportedCatalog);
        }
        Ok(SequenceCatalogSnapshot { native })
    }

    /// Build an unpublished candidate from an export and an opaque source
    /// sequence snapshot using the bundled engine. A read-only candidate
    /// configuration is refused. The file is created exclusively; existing
    /// files and recovery sidecars are refused and never modified or removed.
    ///
    /// The caller must own the enclosing directory/custody lease until final
    /// publication. No writable handle escapes this function. Sequence state
    /// replacement is NOT WAL-backed: failure or process death leaves a failed
    /// candidate which must never be resumed or published. Success requires a
    /// checkpoint, closing every handle, and a new read-only instance whose
    /// complete sequence catalog equals the source snapshot. The caller still
    /// verifies tables, rows, macros, indexes and publication authority.
    pub fn rebuild_from_export<P: AsRef<Path>, E: AsRef<Path>>(
        candidate: P,
        export: E,
        mut config: SystemConfig,
        sequences: &SequenceCatalogSnapshot,
    ) -> Result<(), OfflineRebuildError> {
        let candidate = candidate.as_ref();
        let fail = |message: String| {
            OfflineRebuildError::Engine(Error::FailedQuery(format!("Offline rebuild: {message}")))
        };
        if config.read_only {
            return Err(fail("candidate configuration is read-only".into()));
        }
        if candidate.as_os_str().is_empty() || candidate == Path::new(":memory:") {
            return Err(fail("candidate must be a new on-disk file".into()));
        }
        for suffix in [".wal", ".shadow", ".lock"] {
            let mut sidecar = candidate.as_os_str().to_os_string();
            sidecar.push(suffix);
            match std::fs::symlink_metadata(&sidecar) {
                Err(error) if error.kind() == std::io::ErrorKind::NotFound => {}
                Ok(_) => return Err(fail("candidate has an existing recovery sidecar".into())),
                Err(error) => return Err(fail(error.to_string())),
            }
        }
        let mut options = std::fs::OpenOptions::new();
        options.read(true).write(true).create_new(true);
        #[cfg(unix)]
        {
            use std::os::unix::fs::OpenOptionsExt;
            options.mode(0o600);
        }
        // Atomic exclusive creation also refuses dangling symlinks. Keep the
        // reservation alive through import and verification; the caller owns
        // the private directory and the identity across publication.
        let _reservation = options.open(candidate).map_err(|e| fail(e.to_string()))?;
        let export = export
            .as_ref()
            .to_str()
            .ok_or_else(|| fail("export path is not UTF-8".into()))?;
        let literal = export.replace('\\', "\\\\").replace('\'', "\\'");
        config.auto_checkpoint = false;
        {
            let mut database = Self::new(candidate, config.clone())?;
            {
                let conn = crate::Connection::new(&database)?;
                conn.query(&format!("IMPORT DATABASE '{literal}'"))?;
            }
            // All connections have been destroyed. This private FFI has no
            // public live-database counterpart and cannot mutate the source.
            if !ffi::restore_rebuild_sequence_catalog(
                database.db.get_mut().pin_mut(),
                &sequences.native,
            )
            .map_err(Error::from)?
            {
                return Err(OfflineRebuildError::UnsupportedCatalog);
            }
            {
                let conn = crate::Connection::new(&database)?;
                conn.query("CHECKPOINT;")?;
            }
        }
        let mut reopened = Self::new(candidate, config.read_only(true))?;
        if reopened.sequence_catalog_snapshot()? != *sequences {
            return Err(fail(
                "sequence catalog differs after checkpoint and reopen".into(),
            ));
        }
        Ok(())
    }

    /// Runs a recovery callback after acquiring the database file lock and before WAL replay.
    /// Return true to continue, false to fail construction without replay.
    /// The callback runs synchronously once, cannot access the unfinished database, and must
    /// not open/close another handle for the locked database file. A panic fails construction
    /// before replay (with panic=abort, the process terminates and its OS lock is released).
    pub fn new_with_recovery<P: AsRef<Path>, F: FnOnce() -> bool>(
        path: P,
        config: SystemConfig,
        before_recovery: F,
    ) -> Result<Self, Error> {
        fn run<F: FnOnce() -> bool>(context: usize) -> bool {
            // SAFETY: the synchronous native constructor invokes this callback once, while
            // the stack-owned Option<F> lives. It neither retains nor changes the pointer.
            let state = unsafe { &mut *(context as *mut (Option<F>, bool)) };
            let success = state.0.take().is_some_and(|callback| {
                std::panic::catch_unwind(std::panic::AssertUnwindSafe(callback))
                    .is_ok_and(|success| success)
            });
            state.1 = !success;
            success
        }
        let mut callback = (Some(before_recovery), false);
        let db = ffi::new_database_with_recovery(
            ffi::StringView::new(&path.as_ref().display().to_string()),
            config.buffer_pool_size,
            config.max_num_threads,
            config.enable_compression,
            config.read_only,
            config.max_db_size,
            config.auto_checkpoint,
            config.checkpoint_threshold,
            config.throw_on_wal_replay_failure,
            config.enable_checksums,
            run::<F>,
            std::ptr::addr_of_mut!(callback) as usize,
        );
        match db {
            Ok(db) => Ok(Database {
                db: UnsafeCell::new(db),
                observer: std::sync::RwLock::default(),
            }),
            Err(_) if callback.1 => Err(Error::BeforeRecoveryFailed),
            Err(error) => Err(error.into()),
        }
    }

    /// One bounded, synchronous recovery at the typed strict dry-replay boundary.
    /// The WAL reader is closed, while the original main handle remains locked.
    /// Returning true requires the caller to durably retain evidence and isolate
    /// the active WAL; the engine then loads only the existing checkpoint.
    pub fn new_with_malformed_wal_recovery<P, F>(
        path: P,
        config: SystemConfig,
        recover: F,
    ) -> Result<Self, Error>
    where
        P: AsRef<Path>,
        F: FnOnce(&WalRecoverySnapshot<'_>) -> bool,
    {
        Self::new_with_wal_recovery_admission(path, config, |_| true, recover)
    }

    /// Validate pending recovery evidence under the native lock, before any WAL action.
    pub fn new_with_wal_recovery_admission<P, A, F>(
        path: P,
        config: SystemConfig,
        admit: A,
        recover: F,
    ) -> Result<Self, Error>
    where
        P: AsRef<Path>,
        A: FnOnce(&WalRecoverySnapshot<'_>) -> bool,
        F: FnOnce(&WalRecoverySnapshot<'_>) -> bool,
    {
        Self::new_with_wal_recovery_actions(path, config, admit, |snapshot| {
            if recover(snapshot) {
                WalRecoveryAction::Isolate
            } else {
                WalRecoveryAction::Decline
            }
        })
    }

    /// Explicit typed action; `VerifiedPrefix` requires exact native SHA-256/COMMIT validation.
    pub fn new_with_wal_recovery_actions<P, A, F>(
        path: P,
        config: SystemConfig,
        admit: A,
        recover: F,
    ) -> Result<Self, Error>
    where
        P: AsRef<Path>,
        A: FnOnce(&WalRecoverySnapshot<'_>) -> bool,
        F: FnOnce(&WalRecoverySnapshot<'_>) -> WalRecoveryAction,
    {
        fn run<A, F>(context: usize, native: &ffi::WalRecoveryContext) -> u8
        where
            A: FnOnce(&WalRecoverySnapshot<'_>) -> bool,
            F: FnOnce(&WalRecoverySnapshot<'_>) -> WalRecoveryAction,
        {
            let state = unsafe {
                &mut *(context as *mut (Option<F>, Option<A>, Option<RecoveryCallbackFailure>))
            };
            let snapshot = WalRecoverySnapshot { native };
            let outcome = state.0.take().map(|recover| {
                std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| recover(&snapshot)))
            });
            match outcome {
                Some(Ok(action)) if action != WalRecoveryAction::Decline => action as u8,
                Some(Err(_)) => {
                    state.2 = Some(RecoveryCallbackFailure::RecoveryPanicked);
                    0
                }
                _ => {
                    state.2 = Some(RecoveryCallbackFailure::RecoveryFailed);
                    0
                }
            }
        }
        fn validate<A, F>(context: usize, native: &ffi::WalRecoveryContext) -> bool
        where
            A: FnOnce(&WalRecoverySnapshot<'_>) -> bool,
            F: FnOnce(&WalRecoverySnapshot<'_>) -> WalRecoveryAction,
        {
            let state = unsafe {
                &mut *(context as *mut (Option<F>, Option<A>, Option<RecoveryCallbackFailure>))
            };
            let snapshot = WalRecoverySnapshot { native };
            let outcome = state.1.take().map(|admit| {
                std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| admit(&snapshot)))
            });
            match outcome {
                Some(Ok(true)) => true,
                Some(Err(_)) => {
                    state.2 = Some(RecoveryCallbackFailure::AdmissionPanicked);
                    false
                }
                _ => {
                    state.2 = Some(RecoveryCallbackFailure::AdmissionFailed);
                    false
                }
            }
        }
        let mut callback = (Some(recover), Some(admit), None::<RecoveryCallbackFailure>);
        let db = ffi::new_database_with_malformed_wal_recovery(
            ffi::StringView::new(&path.as_ref().display().to_string()),
            config.buffer_pool_size,
            config.max_num_threads,
            config.enable_compression,
            config.read_only,
            config.max_db_size,
            config.auto_checkpoint,
            config.checkpoint_threshold,
            config.throw_on_wal_replay_failure,
            config.enable_checksums,
            run::<A, F>,
            validate::<A, F>,
            std::ptr::addr_of_mut!(callback) as usize,
        );
        match db {
            Ok(db) => Ok(Database {
                db: UnsafeCell::new(db),
                observer: std::sync::RwLock::default(),
            }),
            Err(error) => Err(match callback.2 {
                Some(RecoveryCallbackFailure::AdmissionFailed) => Error::WalAdmissionFailed,
                Some(RecoveryCallbackFailure::AdmissionPanicked) => Error::WalAdmissionPanicked,
                Some(RecoveryCallbackFailure::RecoveryFailed) => {
                    Error::MalformedWalRecoveryFailed(Box::new(error.into()))
                }
                Some(RecoveryCallbackFailure::RecoveryPanicked) => {
                    Error::MalformedWalRecoveryPanicked(Box::new(error.into()))
                }
                None => error.into(),
            }),
        }
    }

    /// Creates an in-memory database
    ///
    /// Alias for `Database::new(":memory:", config)`
    pub fn in_memory(config: SystemConfig) -> Result<Self, Error> {
        Self::new(IN_MEMORY_DB_NAME, config)
    }

    /// Validated persisted database identity. Exclusive Rust borrowing prevents
    /// this header read from overlapping use through this owner.
    pub fn identity(&mut self) -> Result<String, Error> {
        ffi::database_identity(self.db.get_mut().pin_mut()).map_err(Error::from)
    }
}

impl fmt::Debug for Database {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("Database")
            .field("db", &"Opaque C++ data".to_string())
            .finish()
    }
}

#[cfg(test)]
mod tests {
    use anyhow::{Error, Result};

    use crate::connection::Connection;
    use crate::database::SYSTEM_CONFIG_FOR_TESTS;
    use crate::database::{Database, SystemConfig};
    use crate::value::Value;
    use std::collections::HashSet;
    use std::fs::File;
    use std::io::Write;

    #[test]
    fn offline_rebuild_distinguishes_unexported_types_from_operational_failures() -> Result<()> {
        let root = tempfile::tempdir()?;
        let source = root.path().join("source.db");
        let export = root.path().join("export");
        let candidate = root.path().join("candidate.db");
        {
            let db = Database::new(&source, SYSTEM_CONFIG_FOR_TESTS)?;
            let conn = Connection::new(&db)?;
            conn.query("CREATE NODE TABLE Item(id STRING, PRIMARY KEY(id))")?;
            conn.query("CREATE TYPE CustomTag AS STRING")?;
            let path = export
                .to_string_lossy()
                .replace('\\', "\\\\")
                .replace('\'', "\\'");
            conn.query(&format!("EXPORT DATABASE '{path}'"))?;
            conn.query("CHECKPOINT;")?;
        }
        let mut db = Database::new(&source, SYSTEM_CONFIG_FOR_TESTS.read_only(true))?;
        if !cfg!(lbug_bundled) {
            let error = db.sequence_catalog_snapshot().unwrap_err();
            assert!(matches!(error, super::OfflineRebuildError::Engine(_)));
            assert!(error.to_string().contains("require the bundled engine"));
            assert!(!candidate.exists());
            return Ok(());
        }
        let snapshot = db.sequence_catalog_snapshot()?;
        assert!(matches!(
            Database::rebuild_from_export(&candidate, &export, SYSTEM_CONFIG_FOR_TESTS, &snapshot),
            Err(super::OfflineRebuildError::UnsupportedCatalog)
        ));
        assert!(matches!(
            Database::rebuild_from_export(&source, &export, SYSTEM_CONFIG_FOR_TESTS, &snapshot),
            Err(super::OfflineRebuildError::Engine(_))
        ));
        Ok(())
    }

    #[test]
    fn create_database() -> Result<()> {
        let temp_dir = tempfile::tempdir()?;
        let _db = Database::new(temp_dir.path().join("test"), SYSTEM_CONFIG_FOR_TESTS)?;
        temp_dir.close()?;
        Ok(())
    }

    #[test]
    fn create_database_no_compression() -> Result<()> {
        let temp_dir = tempfile::tempdir()?;
        let _ = Database::new(
            temp_dir.path().join("test"),
            SYSTEM_CONFIG_FOR_TESTS.enable_compression(false),
        )?;
        temp_dir.close()?;
        Ok(())
    }

    #[test]
    fn test_database_read_only() -> Result<()> {
        let temp_dir = tempfile::tempdir()?;
        // Create database first so that it can be opened read-only
        {
            Database::new(temp_dir.path().join("test"), SYSTEM_CONFIG_FOR_TESTS)?;
        }
        let db = Database::new(
            temp_dir.path().join("test"),
            SYSTEM_CONFIG_FOR_TESTS.read_only(true),
        )?;
        let conn = Connection::new(&db)?;
        let result: Error = conn
            .query("CREATE NODE TABLE Person(name STRING, age INT64, PRIMARY KEY(name));")
            .expect_err("Write query should produce an error on a read-only DB")
            .into();

        assert_eq!(
            result.to_string(),
            "Query execution failed: Connection exception: Cannot execute write operations in a read-only database!"
        );
        Ok(())
    }

    #[test]
    fn test_database_max_size() -> Result<()> {
        let temp_dir = tempfile::tempdir()?;
        {
            // Max DB size of 4GB should be fine
            Database::new(
                temp_dir.path().join("test"),
                SystemConfig::default().max_db_size(1 << 32),
            )?;
        }
        {
            Database::new(
                temp_dir.path().join("test"),
                SystemConfig::default().max_db_size(0),
            )
            .expect_err("0 is not a valid max DB size");
        }
        Ok(())
    }

    #[test]
    fn test_database_auto_checkpoint() -> Result<()> {
        let temp_dir = tempfile::tempdir()?;
        let db = Database::new(
            temp_dir.path().join("test"),
            SYSTEM_CONFIG_FOR_TESTS.auto_checkpoint(false),
        )?;
        let conn = Connection::new(&db)?;
        let result = conn.query("CALL current_setting('auto_checkpoint') RETURN *");
        assert_eq!(
            result?.next().unwrap()[0],
            Value::String("False".to_string())
        );
        // check default checkpoint threshold
        let result = conn.query("CALL current_setting('checkpoint_threshold') RETURN *");
        assert_eq!(
            result?.next().unwrap()[0],
            Value::String("16777216".to_string())
        );
        Ok(())
    }

    #[test]
    fn test_database_checkpoint_threshold() -> Result<()> {
        let temp_dir = tempfile::tempdir()?;
        let db = Database::new(
            temp_dir.path().join("test"),
            SYSTEM_CONFIG_FOR_TESTS.checkpoint_threshold(1234),
        )?;
        let conn = Connection::new(&db)?;
        let result = conn.query("CALL current_setting('checkpoint_threshold') RETURN *");
        assert_eq!(
            result?.next().unwrap()[0],
            Value::String("1234".to_string())
        );
        Ok(())
    }

    #[test]
    fn test_database_throw_on_wal_replay_failure() -> Result<()> {
        let temp_dir = tempfile::tempdir()?;
        let db_path = temp_dir.path().join("test");
        let wal_path = db_path.with_extension("wal");
        let mut wal_file = File::create(wal_path)?;
        wal_file.write_all(b"aaaaaaaaaaaaaaaaaaaaaaaa")?;
        let db = Database::new(
            db_path,
            SYSTEM_CONFIG_FOR_TESTS.throw_on_wal_replay_failure(false),
        )?;
        let conn = Connection::new(&db)?;
        let result = conn.query("return 1");
        assert_eq!(result?.next().unwrap()[0], Value::Int64(1));
        Ok(())
    }

    #[test]
    fn test_database_enable_checksums() -> Result<()> {
        let temp_dir = tempfile::tempdir()?;
        let db_path = temp_dir.path().join("test");
        {
            let db = Database::new(
                db_path.clone(),
                SYSTEM_CONFIG_FOR_TESTS
                    .auto_checkpoint(false)
                    .enable_checksums(true),
            )?;
            let conn = Connection::new(&db)?;
            conn.query("call force_checkpoint_on_close=false")?;
            conn.query("create node table testtest1(id int64 primary key)")?;
        }
        {
            Database::new(
                db_path.clone(),
                SYSTEM_CONFIG_FOR_TESTS.enable_checksums(false),
            )
            .expect_err("An error should be thrown if the enable_checksums config doesn't match the one used to produce a WAL file");
        }
        Ok(())
    }

    #[test]
    fn test_empty_fts_index_reopens_and_remains_writable() -> Result<()> {
        let temp_dir = tempfile::tempdir()?;
        let db_path = temp_dir.path().join("test");

        {
            let db = Database::new(&db_path, SYSTEM_CONFIG_FOR_TESTS)?;
            let conn = Connection::new(&db)?;
            conn.query("LOAD EXTENSION FTS")?;
            conn.query("CREATE NODE TABLE EmptyDoc(id STRING PRIMARY KEY, content STRING)")?;
            conn.query("CALL CREATE_FTS_INDEX('EmptyDoc', 'empty_doc_index', ['content'])")?;
            conn.query("CHECKPOINT")?;
        }

        {
            let db = Database::new(&db_path, SYSTEM_CONFIG_FOR_TESTS)?;
            let conn = Connection::new(&db)?;
            conn.query("LOAD EXTENSION FTS")?;
            let mut result = conn.query("MATCH (d:EmptyDoc) RETURN count(d)")?;
            assert_eq!(result.next().unwrap()[0], Value::Int64(0));
            conn.query("CREATE (:EmptyDoc {id: 'doc-1', content: 'reopen remains writable'})")?;
            conn.query("CHECKPOINT")?;
        }

        {
            let db = Database::new(&db_path, SYSTEM_CONFIG_FOR_TESTS)?;
            let conn = Connection::new(&db)?;
            let mut result = conn.query("MATCH (d:EmptyDoc) RETURN d.id")?;
            assert_eq!(
                result.next().unwrap()[0],
                Value::String("doc-1".to_string())
            );
        }

        Ok(())
    }

    #[test]
    fn test_database_in_memory() -> Result<()> {
        use crate::Value;
        let db = Database::in_memory(SYSTEM_CONFIG_FOR_TESTS)?;
        // If the special name is ever changed (or removed) lbug is likely to just create a db directory with that name
        assert!(!std::path::Path::new(crate::database::IN_MEMORY_DB_NAME).exists());

        let conn = Connection::new(&db)?;
        conn.query("CREATE NODE TABLE Person(name STRING, age INT64, PRIMARY KEY(name))")?;
        conn.query("BEGIN TRANSACTION")?;
        conn.query("CREATE (:Person {name: 'Alice', age: 25})")?;
        conn.query("CREATE (:Person {name: 'Bob', age: 30})")?;
        conn.query("COMMIT")?;
        let results: HashSet<String> = conn
            .query("MATCH (p:Person) RETURN p.name")?
            .map(|tuple| {
                assert_eq!(tuple.len(), 1);
                if let Value::String(value) = &tuple[0] {
                    value.clone()
                } else {
                    panic!(
                        "Expected query values to be strings, but got {:?} instead",
                        tuple[0]
                    )
                }
            })
            .collect();
        assert_eq!(
            results,
            HashSet::from(["Alice".to_string(), "Bob".to_string()])
        );
        Ok(())
    }
}
