//! A render lease belongs to one application. Responsive closures run after
//! App::view returns, so they carry the lease into deferred layout as well.
use super::{FeatureId, Instances};
use std::cell::Cell;
use std::rc::Rc;
use std::thread::LocalKey;

/// Per-application storage for automatically managed Studio controller instances.
#[derive(Default)]
pub(crate) struct Store {
    /// Current render epoch used to invalidate deferred work.
    frame: Cell<u64>,
    /// Generated instance table shared by the application’s render frames.
    pub(super) instances: Instances,
}

/// Owner of a render lease for automatically managed components.
pub(crate) struct Scope(
    /// Optional store omitted for sites without automatic controllers.
    Option<Rc<Store>>,
);

/// Current render context carried into deferred responsive layout.
#[derive(Clone, Default)]
pub(super) struct Frame {
    /// Shared application store keeping retained instances available.
    pub store: Rc<Store>,
    /// Render generation captured when the frame was installed.
    pub epoch: u64,
    /// Optional feature identifying the page currently being constructed.
    pub page: Option<FeatureId>,
}

thread_local! {
    //// Thread-local render frame temporarily installed by scopes and responsive builders.
    static ACTIVE: Cell<Option<Frame>> = const { Cell::new(None) };
}

impl Scope {
    /// Retire prior instances, advance the epoch and install a frame until the returned guard
    /// drops.
    pub(crate) fn enter(&self) -> Option<impl Drop + use<>> {
        self.0.as_ref().map(|store| {
            let previous = store.frame.get();
            store.instances.retire(previous);
            let epoch = previous.wrapping_add(1);
            store.frame.set(epoch);
            replace(
                &ACTIVE,
                Some(Frame {
                    store: store.clone(),
                    epoch,
                    page: None,
                }),
            )
        })
    }
}

impl Default for Scope {
    /// Allocate a store only when the generated site has automatic controller state.
    fn default() -> Self {
        // No instance table, allocation or render hook on sites without
        // automatic controllers. Owner-managed controllers live with the owner.
        Self((std::mem::size_of::<Instances>() > 0).then(Rc::default))
    }
}

impl Drop for Scope {
    /// Advance the epoch to invalidate captured frames outliving the application.
    fn drop(&mut self) {
        if let Some(store) = &self.0 {
            store.frame.set(store.frame.get().wrapping_add(1));
        }
    }
}

impl Frame {
    /// Clone the thread's current frame only while its epoch remains valid.
    pub(super) fn current() -> Option<Self> {
        let active = ACTIVE.take();
        ACTIVE.set(active.clone());
        active.filter(Frame::valid)
    }

    /// Compare the captured generation with the owning store's current generation.
    pub(super) fn valid(&self) -> bool {
        self.epoch == self.store.frame.get()
    }
}

/// The displaced value must return to the same thread, including on unwind.
#[must_use]
pub(crate) fn replace<T: 'static>(
    slot: &'static LocalKey<Cell<T>>,
    value: T,
) -> impl Drop + use<T> {
    /// Same-thread guard restoring the displaced local value on normal return or unwind.
    struct Restore<T: 'static> {
        /// Thread-local cell to restore when the guard leaves scope.
        slot: &'static LocalKey<Cell<T>>,
        /// Displaced value held until the single restoration.
        previous: Option<T>,
        /// Marker preventing the restore guard from crossing threads.
        thread: std::marker::PhantomData<Rc<()>>,
    }
    impl<T> Drop for Restore<T> {
        /// Reinstall the saved value in its original thread-local cell.
        fn drop(&mut self) {
            self.slot.set(self.previous.take().unwrap());
        }
    }
    Restore {
        slot,
        previous: Some(slot.replace(value)),
        thread: std::marker::PhantomData,
    }
}

/// Run a closure with a temporary local value and restore the previous value on exit.
pub(crate) fn scoped<T: 'static, R>(
    slot: &'static LocalKey<Cell<T>>,
    value: T,
    f: impl FnOnce() -> R,
) -> R {
    let _restore = replace(slot, value);
    f()
}

/// Build a page with its feature attached to the active render frame.
pub(crate) fn page<T>(feature: FeatureId, build: impl FnOnce() -> T) -> T {
    if std::mem::size_of::<Instances>() == 0 {
        return build();
    }
    let mut frame = Frame::current();
    if let Some(active) = &mut frame {
        active.page = Some(feature);
    }
    let _restore = frame.map(|frame| replace(&ACTIVE, Some(frame)));
    build()
}

/// Capture a frame for responsive layout and reinstall it only while the lease is current.
pub(crate) fn capture<T>(build: impl Fn(iced::Size) -> T) -> impl Fn(iced::Size) -> T {
    let frame = if std::mem::size_of::<Instances>() == 0 {
        None
    } else {
        Frame::current()
    };
    move |size| {
        let _restore = frame
            .as_ref()
            .filter(|f| f.valid())
            .cloned()
            .map(|frame| replace(&ACTIVE, Some(frame)));
        build(size)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn nested_scopes_restore_owned_frames_and_dropped_epochs_expire() {
        let outer = Scope(Some(Rc::default()));
        let _outer = outer.enter().unwrap();
        let original = Frame::current().unwrap();
        let inner = Scope(Some(Rc::default()));
        let active = inner.enter().unwrap();
        let captured = Frame::current().unwrap();
        assert!(!Rc::ptr_eq(&captured.store, &original.store));
        drop(inner);
        assert!(!captured.valid() && Frame::current().is_none());
        drop(active);
        assert!(Rc::ptr_eq(
            &Frame::current().unwrap().store,
            &original.store
        ));
        drop(outer);
        assert!(Frame::current().is_none());
    }
}
