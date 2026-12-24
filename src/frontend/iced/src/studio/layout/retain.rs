//! Layout wrappers can change depth and order. Move each live Iced tree
//! with its named slot before diffing the new wrappers. A nested layout
//! reconciles only its own slots after its enclosing slot has moved.
use super::{Item, Node};
use crate::decoration::Decoration;
use crate::fluent_theme::Element;
use iced::advanced::widget::{Tree, tree::Tag};
use std::cell::RefCell;
use std::rc::Rc;

type Moved = Rc<RefCell<Vec<Vec<Tree>>>>;

pub(super) struct Slots<'a, M> {
    items: Vec<Option<Item<'a, M>>>,
    moved: Moved,
}

impl<'a, M: 'a> Slots<'a, M> {
    pub(super) fn new(items: Vec<Item<'a, M>>) -> Self {
        Self {
            items: items.into_iter().map(Some).collect(),
            moved: Moved::default(),
        }
    }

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

struct Marker {
    index: usize,
    moved: Moved,
}
#[derive(Default)]
struct Slot(usize);

impl Decoration for Marker {
    type State = Slot;

    fn diff<M>(&mut self, tree: &mut Tree, child: &mut Element<'_, M>) {
        tree.state.downcast_mut::<Slot>().0 = self.index;
        if let Some(saved) = self.moved.borrow_mut().get_mut(self.index) {
            tree.children = std::mem::take(saved);
        }
        tree.diff_children(std::slice::from_mut(child));
    }
}

struct Composition {
    root: &'static Node,
    count: usize,
    moved: Moved,
}
#[derive(Default)]
struct Previous(Option<&'static Node>);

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
    type State = Previous;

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
