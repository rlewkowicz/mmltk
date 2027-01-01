//! Layout wrappers can change depth and order. Move each live Iced tree
//! with its named slot before diffing the new wrappers. A nested layout
//! reconciles only its own slots after its enclosing slot has moved.
use super::{Item, Node};
use crate::decoration::Decoration;
use crate::fluent_theme::Element;
use iced::advanced::widget::{Tree, tree::Tag};
use std::cell::RefCell;
use std::rc::Rc;

/// Shared temporary storage for moving retained child trees between layout wrappers.
type Moved = Rc<RefCell<Vec<Vec<Tree>>>>;

/// Single-use typed children waiting for placement in a checked layout.
pub(super) struct Slots<'a, M> {
    /// Original items consumed in the order named slots are encountered.
    items: Vec<Option<Item<'a, M>>>,
    /// Moved child trees shared with markers in the replacement layout.
    moved: Moved,
}

impl<'a, M: 'a> Slots<'a, M> {
    /// Wrap all supplied children in initially occupied slots.
    pub(super) fn new(items: Vec<Item<'a, M>>) -> Self {
        Self {
            items: items.into_iter().map(Some).collect(),
            moved: Moved::default(),
        }
    }

    /// Consume a checked slot exactly once and mark its child for later state recovery.
    pub(super) fn take(&mut self, index: usize) -> Item<'a, M> {
        let marker = Marker {
            index,
            moved: self.moved.clone(),
        };
        self.items[index]
            .take()
            .expect("one use of each checked slot")
            .wrap(|child| marker.wrap(child))
    }

    /// Verify slot consumption in debug builds and wrap the composed root for reconciliation.
    pub(super) fn finish(self, root: &'static Node, view: Element<'a, M>) -> Element<'a, M> {
        debug_assert!(self.items.iter().all(Option::is_none));
        Composition {
            root,
            count: self.items.len(),
            moved: self.moved,
        }
        .wrap(view)
    }
}

/// Decoration restoring one slot's retained tree before child reconciliation.
struct Marker {
    /// Canonical index of the wrapped slot.
    index: usize,
    /// Temporary trees collected from the previous layout.
    moved: Moved,
}
/// Tree tag storing the position of a named layout child.
#[derive(Default)]
struct Slot(
    /// Original index used to recover this slot after wrappers change.
    usize,
);

impl Decoration for Marker {
    /// Associate the marker with its slot index in retained state.
    type State = Slot;

    /// Install any moved child trees before diffing the wrapped element.
    fn diff<M>(&mut self, tree: &mut Tree, child: &mut Element<'_, M>) {
        tree.state.downcast_mut::<Slot>().0 = self.index;
        if let Some(saved) = self.moved.borrow_mut().get_mut(self.index) {
            tree.children = std::mem::take(saved);
        }
        tree.diff_children(std::slice::from_mut(child));
    }
}

/// Root decoration coordinating slot moves across layout changes.
struct Composition {
    /// Static root node whose identity distinguishes the selected layout.
    root: &'static Node,
    /// Number of named slots owned by this composition.
    count: usize,
    /// Transfer storage used by markers in this layout scope.
    moved: Moved,
}
/// Previously composed root used for identity comparison.
#[derive(Default)]
struct Previous(
    /// Last static root pointer, absent before first reconciliation.
    Option<&'static Node>,
);

/// Extract child trees at slot boundaries without descending into nested compositions.
fn collect(tree: &mut Tree, slots: &mut [Vec<Tree>]) {
    if tree.tag == Tag::of::<Slot>() {
        let index = tree.state.downcast_ref::<Slot>().0;
        if let Some(slot) = slots.get_mut(index) {
            *slot = std::mem::take(&mut tree.children)
        }
    } else {
        for child in &mut tree.children {
            collect(child, slots)
        }
    }
}

impl Decoration for Composition {
    /// Retain the previous template root for change detection.
    type State = Previous;

    /// Collect and restore named slot trees on a root change, clearing temporary storage after
    /// diff.
    fn diff<M>(&mut self, tree: &mut Tree, child: &mut Element<'_, M>) {
        let previous = tree.state.downcast_mut::<Previous>().0.replace(self.root);
        if previous.is_some_and(|root| !std::ptr::eq(root, self.root)) {
            let mut moved = self.moved.borrow_mut();
            moved.resize_with(self.count, Vec::new);
            collect(tree, &mut moved);
            tree.children.clear();
        }
        tree.diff_children(std::slice::from_mut(child));
        self.moved.borrow_mut().clear();
    }
}
