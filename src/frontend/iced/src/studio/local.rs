//! A render lease belongs to one application. Responsive closures run after
//! App::view returns, so they carry the lease into deferred layout as well.
use super::{FeatureId, Instances};
use std::cell::Cell;
use std::rc::Rc;

#[derive(Default)]
pub(crate) struct Store {
    frame: Cell<u64>,
    pub(super) instances: Instances,
}

pub(crate) struct Scope(Option<Rc<Store>>);

#[derive(Clone, Default)]
pub(super) struct Frame {
    pub store: Rc<Store>,
    pub epoch: u64,
    pub page: Option<FeatureId>,
}

thread_local! {
    static ACTIVE: Cell<Option<Frame>> = const { Cell::new(None) };
}

impl Scope {
    pub(crate) fn enter(&self) -> Option<impl Drop + use<>> {
        self.0.as_ref().map(|store| {
            let previous = store.frame.get();
            store.instances.retire(previous);
            let epoch = previous.wrapping_add(1);
            store.frame.set(epoch);
            Restore::enter(Frame {
                store: store.clone(),
                epoch,
                page: None,
            })
        })
    }
}

impl Default for Scope {
    fn default() -> Self {
        // No instance table, allocation or render hook on sites without
        // automatic controllers. Owner-managed controllers live with the owner.
        Self((std::mem::size_of::<Instances>() > 0).then(Rc::default))
    }
}

impl Drop for Scope {
    fn drop(&mut self) {
        if let Some(store) = &self.0 {
            store.frame.set(store.frame.get().wrapping_add(1));
        }
    }
}

impl Frame {
    pub(super) fn current() -> Option<Self> {
        let active = ACTIVE.take();
        ACTIVE.set(active.clone());
        active
    }

    pub(super) fn valid(&self) -> bool {
        self.epoch == self.store.frame.get()
    }
}

struct Restore(Option<Frame>);

impl Restore {
    fn enter(frame: Frame) -> Self {
        Self(ACTIVE.replace(Some(frame)))
    }
}

impl Drop for Restore {
    fn drop(&mut self) {
        ACTIVE.set(self.0.take());
    }
}

pub(crate) fn page<T>(feature: FeatureId, build: impl FnOnce() -> T) -> T {
    if std::mem::size_of::<Instances>() == 0 {
        return build();
    }
    let mut frame = Frame::current();
    if let Some(active) = &mut frame {
        active.page = Some(feature);
    }
    let _restore = frame.map(Restore::enter);
    build()
}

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
            .map(Restore::enter);
        build(size)
    }
}
