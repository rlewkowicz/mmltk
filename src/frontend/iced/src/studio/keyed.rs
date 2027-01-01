//! Give a list's direct grid or flow children persistent identities without
//! changing their layout or inserting a widget around individual rows.
use crate::decoration::Decoration;
use crate::fluent_theme::{Element, Theme};
use crate::message::Message;
use iced::advanced::{Layout, Shell, Widget, layout, mouse, overlay, renderer, widget};
use iced::{Event, Length, Rectangle, Renderer, Size, Vector, touch, window};
use std::any::Any;
use std::cell::Cell;
use std::collections::{HashMap, hash_map::Entry};
use std::hash::Hash;

/// A key on one element resets its widget state without introducing a
/// column. Its parent still sees the original fill, fixed or intrinsic size.
pub(super) fn single<'a, M: 'a, K: Copy + PartialEq + 'static>(
    key: K,
    child: Element<'a, M>,
) -> Element<'a, M> {
    Identity(key).wrap(child)
}

/// Decoration resetting a child when its owner-provided identity changes.
struct Identity<K>(
    /// Typed key associated with this instance of the child.
    K,
);

impl<K: Copy + PartialEq + 'static> Decoration for Identity<K> {
    /// Previously observed child key, absent on the first reconciliation.
    type State = Option<K>;

    /// Install the new key and request a reset only when an existing key changes.
    fn child_key_changed(&self, previous: &mut Self::State) -> bool {
        previous.replace(self.0).is_some_and(|key| key != self.0)
    }
}

/// Location of a child identity collision reported to the enclosing surface.
#[derive(Clone, Copy)]
struct Duplicate {
    /// Name of the component producing the conflicting children.
    component: &'static str,
    /// Static child insertion site at which duplication was observed.
    site: u32,
}

/// Local delivery state limiting duplicate-key notifications per update.
#[derive(Clone, Copy)]
enum Delivery {
    /// No enclosing surface is collecting key failures.
    Outside,
    /// The current update can accept one duplicate-key notice.
    Ready,
    /// A child has already claimed this update's delivery opportunity.
    Taken(
        /// First conflict reserved for publication to the application.
        Duplicate,
    ),
}

thread_local! {
    //// Thread-local delivery slot scoped by the surface processing input.
    static DELIVERY: Cell<Delivery> = const { Cell::new(Delivery::Outside) };
}

/// Collect a typed failure across Iced's local message maps. The enclosing
/// surface owns the notice. A second blocked list defers to the next frame so
/// delivery is bounded even when one projection breaks many children.
pub(crate) fn report(shell: &mut Shell<'_, Message>, update: impl FnOnce(&mut Shell<'_, Message>)) {
    super::local::scoped(&DELIVERY, Delivery::Ready, || {
        update(shell);
        if let Delivery::Taken(Duplicate { component, site }) = DELIVERY.get() {
            shell.publish(Message::DuplicateKey { component, site });
        }
    });
}

/// Some native lists permit repeated identities. Distinguish only the equal
/// rows, keeping a row's key stable when an unrelated row appears or retires.
pub(crate) fn occurrences<'a, T, K: Eq + Hash>(
    rows: &'a [T],
    key: impl Fn(&'a T) -> K,
) -> impl Iterator<Item = (&'a T, usize)> {
    let mut counts = HashMap::with_capacity(rows.len());
    rows.iter().map(move |row| {
        let next = counts.entry(key(row)).or_insert(0);
        let occurrence = *next;
        *next += 1;
        (row, occurrence)
    })
}

/// One homogeneous key map per insertion site, preserving typed equality even across hash
/// collisions.
trait Positions: Any {
    /// Populate previous positions for identities surviving into the new view.
    fn remap(&self, previous: &dyn Positions, from: &mut [usize]);
}

impl<K: Eq + Hash + 'static> Positions for HashMap<K, usize> {
    /// Copy indices for equal typed keys when the old site uses the same key type.
    fn remap(&self, previous: &dyn Positions, from: &mut [usize]) {
        if let Some(previous) = (previous as &dyn Any).downcast_ref::<Self>() {
            for (key, &index) in self {
                if let Some(&old) = previous.get(key) {
                    from[index] = old;
                }
            }
        }
    }
}

/// Child indexing policy for one compiled insertion site.
enum Site {
    /// Reserve a single known child position.
    Fixed(
        /// Document-order position of this fixed slot.
        usize,
    ),
    /// Track a collection indexed by caller-provided row keys.
    Rows(
        /// Type-erased site map retaining concrete key comparisons internally.
        Box<dyn Positions>,
    ),
}

/// Maximum fixed sites stored inline before switching to indexed lookup. Small groups use array
/// positions with a short bounded linear search.
const INLINE_SITES: usize = 6;

/// Storage for fixed positions and keyed rows in a component.
enum Sites {
    /// Short sequence of fixed sites in child order.
    Inline(
        /// Site identifiers indexed directly by their child positions.
        [u32; INLINE_SITES],
    ),
    /// Lookup table supporting larger components and dynamic row lists.
    Indexed(
        /// Compiled site identifiers mapped to fixed or keyed child positions.
        HashMap<u32, Site>,
    ),
}

impl Default for Sites {
    /// Start with an empty inline group of fixed sites.
    fn default() -> Self {
        Self::Inline([0; INLINE_SITES])
    }
}

impl Sites {
    /// Migrate existing fixed positions to the map on first indexed use.
    fn indexed(&mut self, count: usize) -> &mut HashMap<u32, Site> {
        if let Self::Inline(fixed) = self {
            let mut index = HashMap::with_capacity(count + 1);
            for (position, &site) in fixed[..count].iter().enumerate() {
                index.insert(site, Site::Fixed(position));
            }
            *self = Self::Indexed(index);
        }
        let Self::Indexed(index) = self else {
            unreachable!();
        };
        index
    }
}

/// Child identities accumulated while building one component projection.
#[derive(Default)]
pub(super) struct Keys {
    /// Component name used when reporting a duplicate.
    component: &'static str,
    /// Fixed and keyed positions for this projection.
    sites: Sites,
    /// Number of children registered in document order.
    count: usize,
    /// First insertion site with a repeated identity, if any.
    duplicate: Option<u32>,
}

impl Keys {
    /// Begin collecting child positions for the named component.
    pub(super) fn new(component: &'static str) -> Self {
        Self {
            component,
            ..Self::default()
        }
    }

    /// Append one fixed child and remember any repeated insertion site.
    pub(super) fn fixed(&mut self, site: u32) {
        let duplicate = if let Sites::Inline(sites) = &mut self.sites
            && self.count < INLINE_SITES
        {
            let duplicate = sites[..self.count].contains(&site);
            sites[self.count] = site;
            duplicate
        } else {
            self.sites
                .indexed(self.count)
                .insert(site, Site::Fixed(self.count))
                .is_some()
        };
        if duplicate {
            self.duplicate.get_or_insert(site);
        }
        self.count += 1;
    }

    /// Append a typed row key and remember the first duplicate within its site.
    pub(super) fn push<K: Eq + Hash + 'static>(&mut self, site: u32, key: K) {
        let Site::Rows(rows) = self
            .sites
            .indexed(self.count)
            .entry(site)
            .or_insert_with(|| Site::Rows(Box::new(HashMap::<K, usize>::new())))
        else {
            unreachable!("one key kind per child site");
        };
        let rows = (rows.as_mut() as &mut dyn Any)
            .downcast_mut::<HashMap<K, usize>>()
            .expect("one key type per child site");
        match rows.entry(key) {
            Entry::Vacant(slot) => {
                slot.insert(self.count);
            }
            Entry::Occupied(_) => {
                self.duplicate.get_or_insert(site);
            }
        }
        self.count += 1;
    }

    /// Wrap owned content so a conflicting projection can retain the prior valid view.
    pub(super) fn mount<M: 'static>(self, content: Element<'static, M>) -> Element<'static, M> {
        self.layout::<M, Element<'static, M>>(content)
    }

    /// Fixed slots are known unique at compile time. Their widgets may
    /// borrow the current owner, so retain only positions and child trees.
    pub(super) fn slots<'a, M: 'a>(self, content: Element<'a, M>) -> Element<'a, M> {
        debug_assert!(self.duplicate.is_none());
        self.layout::<M, ()>(content)
    }

    /// Build the keyed wrapper using the storage policy selected by the caller.
    fn layout<'a, M: 'a, S: Storage<'a, M>>(self, content: Element<'a, M>) -> Element<'a, M> {
        Element::new(Keyed::<M, S> {
            size: content.as_widget().size(),
            keys: Some(self),
            incoming: Some(content),
            storage: std::marker::PhantomData,
        })
    }

    /// Find a fixed site's original child index in either storage representation.
    fn fixed_index(&self, site: &u32) -> Option<usize> {
        match &self.sites {
            Sites::Inline(sites) => sites[..self.count].iter().position(|id| id == site),
            Sites::Indexed(sites) => match sites.get(site) {
                Some(Site::Fixed(index)) => Some(*index),
                _ => None,
            },
        }
    }

    /// Reorder retained child trees by matching identity and report whether the mapping changed.
    fn reconcile(
        &self,
        previous: &Self,
        children: &mut Vec<widget::Tree>,
        from: &mut Vec<usize>,
        scratch: &mut Vec<widget::Tree>,
    ) -> bool {
        if let (Sites::Inline(sites), Sites::Inline(old)) = (&self.sites, &previous.sites)
            && self.count == previous.count
            && self.count == children.len()
            && sites == old
        {
            return false;
        }
        let mut inline;
        let from: &mut [usize] = if self.count <= INLINE_SITES {
            inline = [usize::MAX; INLINE_SITES];
            &mut inline[..self.count]
        } else {
            from.clear();
            from.resize(self.count, usize::MAX);
            from
        };
        // Groups may cross the limit as rows appear and disappear. If
        // either side is inline, only those fixed children can survive.
        match (&self.sites, &previous.sites) {
            (Sites::Inline(sites), _) => {
                for (slot, site) in from.iter_mut().zip(sites) {
                    if let Some(index) = previous.fixed_index(site) {
                        *slot = index;
                    }
                }
            }
            (_, Sites::Inline(old)) => {
                for (index, site) in old[..previous.count].iter().enumerate() {
                    if let Some(slot) = self.fixed_index(site) {
                        from[slot] = index;
                    }
                }
            }
            (Sites::Indexed(sites), Sites::Indexed(old)) => {
                for (site, positions) in sites {
                    match (positions, old.get(site)) {
                        (Site::Fixed(index), Some(Site::Fixed(old))) => from[*index] = *old,
                        (Site::Rows(rows), Some(Site::Rows(old))) => rows.remap(&**old, from),
                        _ => {}
                    }
                }
            }
        }
        if children.len() == self.count && from.iter().copied().eq(0..self.count) {
            return false;
        }
        // Keep the existing allocation for the next change. Dropping removed
        // child trees now also releases their gestures and subscriptions.
        scratch.extend(from.iter().map(|&index| {
            children
                .get_mut(index)
                .map_or_else(widget::Tree::empty, |tree| {
                    std::mem::replace(tree, widget::Tree::empty())
                })
        }));
        std::mem::swap(children, scratch);
        scratch.clear();
        true
    }
}

/// Select borrowed view access or retained content to survive duplicate-key projections. Retained
/// collections keep their last valid presentation on a collision.
trait Storage<'view, M>: 'static {
    /// Create storage before a first valid projection is accepted.
    fn initial() -> Self;
    /// Make a validated incoming projection available to the widget.
    fn accept(&mut self, incoming: &mut Option<Element<'view, M>>);
    /// Borrow the projection that should currently be shown.
    fn active<'a>(&'a self, incoming: &'a Option<Element<'view, M>>) -> &'a Element<'view, M>;
    /// Borrow the active projection mutably for Iced operations.
    fn active_mut<'a>(
        &'a mut self,
        incoming: &'a mut Option<Element<'view, M>>,
    ) -> &'a mut Element<'view, M>;
}

impl<'view, M> Storage<'view, M> for () {
    /// Use unit state because borrowed content remains with the current view.
    fn initial() -> Self {}
    /// Leave borrowed content in the incoming view after validation.
    fn accept(&mut self, _: &mut Option<Element<'view, M>>) {}
    /// Borrow the incoming element from the current view.
    fn active<'a>(&'a self, incoming: &'a Option<Element<'view, M>>) -> &'a Element<'view, M> {
        incoming.as_ref().unwrap()
    }
    /// Mutably access the current view's borrowed element.
    fn active_mut<'a>(
        &'a mut self,
        incoming: &'a mut Option<Element<'view, M>>,
    ) -> &'a mut Element<'view, M> {
        incoming.as_mut().unwrap()
    }
}

impl<M: 'static> Storage<'static, M> for Element<'static, M> {
    /// Supply an empty zero-sized widget until the first valid owned projection.
    fn initial() -> Self {
        iced::widget::space().width(0).height(0).into()
    }
    /// Move accepted content into persistent storage, replacing the previous projection.
    fn accept(&mut self, incoming: &mut Option<Self>) {
        *self = incoming.take().unwrap();
    }
    /// Borrow the retained projection even if the incoming one was rejected.
    fn active<'a>(&'a self, _: &'a Option<Self>) -> &'a Self {
        self
    }
    /// Access the last accepted owned widget for mutable operations.
    fn active_mut<'a>(&'a mut self, _: &'a mut Option<Self>) -> &'a mut Self {
        self
    }
}

/// Iced wrapper reconciling child trees by stable typed identities.
struct Keyed<'view, M, S> {
    /// Requested size of the active projection after reconciliation.
    size: Size<Length>,
    /// New projection's identity map consumed during diff.
    keys: Option<Keys>,
    /// Content awaiting validation or held by the borrowing policy.
    incoming: Option<Element<'view, M>>,
    /// Type marker selecting the retained or borrowed storage strategy.
    storage: std::marker::PhantomData<S>,
}

/// Persistent content, reconciliation buffers and input guards for a keyed group.
struct State<S> {
    /// Accepted element storage governed by the wrapper's policy.
    content: S,
    /// Positions saved from the most recent valid projection.
    keys: Keys,
    /// Reusable mapping from new child positions to old indices.
    from: Vec<usize>,
    /// Temporary tree storage used during identity-based moves.
    scratch: Vec<widget::Tree>,
    /// Whether conflicting keys currently prevent interaction.
    blocked: bool,
    /// Duplicate-key diagnostic waiting for an enclosing delivery opportunity.
    pending: Option<Duplicate>,
    /// Whether a press began inside the active widget bounds.
    pointer_down: bool,
    /// Whether displaced input must be cancelled before the next delivery.
    cancel: bool,
}

impl<'view, M: 'view, S: Storage<'view, M>> Widget<M, Theme, Renderer> for Keyed<'view, M, S> {
    /// Identify retained tree state by its content storage policy.
    fn tag(&self) -> widget::tree::Tag {
        widget::tree::Tag::of::<State<S>>()
    }

    /// Initialize empty remapping buffers and a clear input state.
    fn state(&self) -> widget::tree::State {
        widget::tree::State::new(State::<S> {
            content: S::initial(),
            keys: Keys::default(),
            from: Vec::new(),
            scratch: Vec::new(),
            blocked: false,
            pending: None,
            pointer_down: false,
            cancel: false,
        })
    }

    /// Reject duplicate projections or reconcile retained children and invalidate displaced
    /// presses.
    fn diff(&mut self, tree: &mut widget::Tree) {
        let state = tree.state.downcast_mut::<State<S>>();
        if tree.children.is_empty() {
            tree.children.push(widget::Tree::empty());
        }
        if let Some(keys) = self.keys.take() {
            if let Some(site) = keys.duplicate {
                #[cfg(target_arch = "wasm32")]
                if !state.blocked && crate::presentation_surface::surface_trace_enabled() {
                    crate::presentation_surface::emit_surface_trace(&format!(
                        r#"{{"event":"studio.duplicate-key","site":{site},"children":{}}}"#,
                        keys.count
                    ));
                }
                if !state.blocked {
                    state.pending = Some(Duplicate {
                        component: keys.component,
                        site,
                    });
                }
                state.blocked = true;
                state.cancel |= state.pointer_down;
            } else {
                let changed = keys.reconcile(
                    &state.keys,
                    &mut tree.children[0].children,
                    &mut state.from,
                    &mut state.scratch,
                );
                state.cancel |= changed && state.pointer_down;
                state.blocked = false;
                state.pending = None;
                state.content.accept(&mut self.incoming);
                state.keys = keys;
            }
        }
        let content = state.content.active_mut(&mut self.incoming);
        tree.children[0].diff(content.as_widget_mut());
        self.size = content.as_widget().size();
    }

    /// Return the measured size request of the active projection.
    fn size(&self) -> Size<Length> {
        self.size
    }

    /// Lay out the active widget using its reconciled child tree.
    fn layout(
        &mut self,
        tree: &mut widget::Tree,
        renderer: &Renderer,
        limits: &layout::Limits,
    ) -> layout::Node {
        let state = tree.state.downcast_mut::<State<S>>();
        state
            .content
            .active_mut(&mut self.incoming)
            .as_widget_mut()
            .layout(&mut tree.children[0], renderer, limits)
    }

    // CLEANUP-IGNORE: Iced draw signature. Keyed delivery selects retained content and blocks the cursor on duplicate keys.
    /// Paint the active projection with pointer feedback suppressed for duplicate keys.
    fn draw(
        &self,
        tree: &widget::Tree,
        renderer: &mut Renderer,
        theme: &Theme,
        style: &renderer::Style,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
    ) {
        let state = tree.state.downcast_ref::<State<S>>();
        state.content.active(&self.incoming).as_widget().draw(
            &tree.children[0],
            renderer,
            theme,
            style,
            layout,
            if state.blocked {
                mouse::Cursor::Unavailable
            } else {
                cursor
            },
            viewport,
        );
    }

    /// Forward widget operations only while the projection has unambiguous keys.
    fn operate(
        &mut self,
        tree: &mut widget::Tree,
        layout: Layout<'_>,
        renderer: &Renderer,
        operation: &mut dyn widget::Operation,
    ) {
        let state = tree.state.downcast_mut::<State<S>>();
        if !state.blocked {
            state
                .content
                .active_mut(&mut self.incoming)
                .as_widget_mut()
                .operate(&mut tree.children[0], layout, renderer, operation);
        }
    }

    /// Cancel displaced presses and deliver pending conflicts before forwarding permitted input.
    fn update(
        &mut self,
        tree: &mut widget::Tree,
        event: &Event,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        renderer: &Renderer,
        shell: &mut Shell<'_, M>,
        viewport: &Rectangle,
    ) {
        let state = tree.state.downcast_mut::<State<S>>();
        let content = state.content.active_mut(&mut self.incoming);
        if std::mem::take(&mut state.cancel) {
            // The displaced row no longer owns a deliverable action.
            drop(crate::view::shared::transition::cancel_widget_input(
                content,
                &mut tree.children[0],
                layout,
                renderer,
                shell,
                viewport,
            ));
            state.pointer_down = false;
        }
        if state.blocked {
            if let Some(issue) = state.pending {
                match DELIVERY.get() {
                    Delivery::Ready => {
                        DELIVERY.set(Delivery::Taken(issue));
                        state.pending = None;
                    }
                    Delivery::Taken(_) => shell.request_redraw(),
                    Delivery::Outside => {}
                }
            }
            return;
        }
        match event {
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left))
            | Event::Touch(touch::Event::FingerPressed { .. }) => {
                state.pointer_down = cursor.is_over(layout.bounds());
            }
            Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left))
            | Event::Touch(touch::Event::FingerLifted { .. } | touch::Event::FingerLost { .. })
            | Event::Window(window::Event::Unfocused) => state.pointer_down = false,
            _ => {}
        }
        content.as_widget_mut().update(
            // CLEANUP-IGNORE: Iced Widget::update arguments after keyed delivery and cancellation.
            &mut tree.children[0],
            event,
            layout,
            cursor,
            renderer,
            shell,
            viewport,
        );
    }

    /// Suppress pointer interaction while child identity is ambiguous.
    fn mouse_interaction(
        &self,
        tree: &widget::Tree,
        layout: Layout<'_>,
        cursor: mouse::Cursor,
        viewport: &Rectangle,
        renderer: &Renderer,
    ) -> mouse::Interaction {
        let state = tree.state.downcast_ref::<State<S>>();
        if state.blocked {
            return mouse::Interaction::None;
        }
        state
            .content
            .active(&self.incoming)
            .as_widget()
            .mouse_interaction(&tree.children[0], layout, cursor, viewport, renderer)
    }

    /// Expose the active projection’s overlays unless conflicting keys block interaction.
    fn overlay<'a>(
        &'a mut self,
        tree: &'a mut widget::Tree,
        layout: Layout<'a>,
        renderer: &Renderer,
        viewport: &Rectangle,
        translation: Vector,
    ) -> Option<overlay::Element<'a, M, Theme, Renderer>> {
        let state = tree.state.downcast_mut::<State<S>>();
        if state.blocked {
            return None;
        }
        state
            .content
            .active_mut(&mut self.incoming)
            .as_widget_mut()
            .overlay(
                &mut tree.children[0],
                layout,
                renderer,
                viewport,
                translation,
            )
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    type OwnedState = State<Element<'static, ()>>;

    #[test]
    fn a_single_branch_forwards_the_original_operations_and_keeps_only_a_matching_press() {
        use crate::test_support::widgets::{InputHarness, pointer_event, renderer};
        let controls = |active| {
            let mut keys = Keys::new("Branch");
            keys.fixed(if active { 1 } else { 2 });
            let child = iced::widget::button(iced::widget::space())
                .width(80)
                .height(32)
                .on_press(active);
            super::super::element::div_with(
                Default::default(),
                vec![super::super::flow::Item::native(child.into())],
                |layout| keys.slots(layout),
            )
        };
        let renderer = renderer();
        let point = iced::Point::new(8.0, 8.0);
        for touch in [false, true] {
            let mut input = InputHarness::new(controls(false), &renderer);
            let send = |input: &mut InputHarness<'_>, pressed| {
                input.send(
                    pointer_event(pressed, touch, point),
                    mouse::Cursor::Available(point),
                )
            };
            for (choice, expected) in [(false, Some(false)), (true, None), (true, Some(true))] {
                assert!(send(&mut input, true).is_empty());
                input.replace(controls(choice));
                assert_eq!(send(&mut input, false).as_slice(), expected.as_slice());
            }
        }
    }

    #[test]
    fn optional_borrowed_slots_keep_the_following_child_tree() {
        fn view<'a>(name: &'a str, leading: bool) -> Element<'a, &'a str> {
            let mut keys = Keys::default();
            let mut row = iced::widget::Row::new();
            if leading {
                keys.fixed(1);
                row = row.push(iced::widget::space());
            }
            keys.fixed(2);
            row = row.push(iced::widget::space());
            keys.fixed(3);
            row = row.push(iced::widget::button(iced::widget::text(name)).on_press(name));
            keys.slots(row.into())
        }
        let mut tree = widget::Tree::empty();
        {
            let name = String::from("First");
            tree.diff(view(&name, false).as_widget_mut());
            tree.children[0].children[0].state = widget::tree::State::new(37_u32);
        }
        for (leading, index) in [(true, 1), (false, 0)] {
            let name = String::from("Next");
            tree.diff(view(&name, leading).as_widget_mut());
            assert_eq!(
                *tree.children[0].children[index].state.downcast_ref::<u32>(),
                37
            );
        }
    }

    #[test]
    fn fixed_children_survive_wide_groups_and_repeated_rows() {
        let view = |middle: usize, repeated: bool| {
            let mut keys = Keys::new("Group");
            keys.fixed(u32::MAX);
            let mut row = iced::widget::Row::new().push(iced::widget::space());
            for index in 1..=middle {
                if repeated {
                    keys.push(1, index);
                } else {
                    keys.fixed(index as u32);
                }
                row = row.push(iced::widget::space());
            }
            keys.fixed(0);
            keys.mount::<()>(row.push(iced::widget::space()).into())
        };

        let mut tree = widget::Tree::empty();
        tree.diff(view(0, false).as_widget_mut());
        for (index, child) in tree.children[0].children.iter_mut().enumerate() {
            child.state = widget::tree::State::new(index);
        }
        tree.state.downcast_mut::<OwnedState>().pointer_down = true;
        tree.diff(view(0, false).as_widget_mut());
        let state = tree.state.downcast_ref::<OwnedState>();
        assert_eq!(state.from.capacity(), 0);
        assert!(!state.cancel);

        for (middle, repeated, inline) in [
            (INLINE_SITES - 2, false, true),
            (INLINE_SITES - 1, false, false),
            (0, false, true),
            (128, true, false),
            (0, true, true),
        ] {
            tree.state.downcast_mut::<OwnedState>().cancel = false;
            tree.diff(view(middle, repeated).as_widget_mut());
            let state = tree.state.downcast_ref::<OwnedState>();
            assert_eq!(matches!(state.keys.sites, Sites::Inline(_)), inline);
            assert!(!state.blocked);
            assert!(state.cancel);
            let children = &tree.children[0].children;
            assert_eq!(*children[0].state.downcast_ref::<usize>(), 0);
            assert_eq!(*children[middle + 1].state.downcast_ref::<usize>(), 1);
        }
    }

    #[test]
    fn first_duplicate_site_survives_promotion() {
        for count in [1, INLINE_SITES, INLINE_SITES + 1] {
            let mut keys = Keys::default();
            for site in 0..count as u32 {
                keys.fixed(site);
            }
            assert_eq!(keys.duplicate, None);
            keys.fixed(0);
            keys.push(u32::MAX, 7);
            keys.push(u32::MAX, 7);
            assert_eq!(keys.duplicate, Some(0));
        }
    }

    // Every key has the same hash. Equality still distinguishes the rows.
    #[derive(Eq, PartialEq)]
    struct Row(u32);
    impl Hash for Row {
        fn hash<H: std::hash::Hasher>(&self, state: &mut H) {
            0u8.hash(state);
        }
    }

    #[test]
    fn repeated_rows_are_counted_per_identity_even_with_hash_collisions() {
        let rows = [Row(7), Row(4), Row(7), Row(2), Row(4), Row(7)];
        let identities = occurrences(&rows, |row| row)
            .map(|(row, occurrence)| (row.0, occurrence))
            .collect::<Vec<_>>();
        assert_eq!(identities, [(7, 0), (4, 0), (7, 1), (2, 0), (4, 1), (7, 2)]);
    }

    fn install(tree: &mut widget::Tree, rows: &[(u32, u32)]) {
        let mut keys = Keys::default();
        let mut children: Vec<Element<'static, ()>> = Vec::new();
        for &(site, key) in rows {
            keys.push(site, Row(key));
            children.push(iced::widget::space().width(5).height(3).into());
        }
        let mut content = keys.mount(
            iced::widget::Grid::from_vec(children)
                .responsive_columns(5.0, 2)
                .into(),
        );
        tree.diff(content.as_widget_mut());
    }

    #[test]
    fn reorder_insertion_and_removal_keep_only_matching_slots() {
        let mut tree = widget::Tree::empty();
        install(&mut tree, &[(1, 10), (1, 20), (2, 10)]);
        for (index, row) in tree.children[0].children.iter_mut().enumerate() {
            row.state = widget::tree::State::new(index);
        }
        tree.state.downcast_mut::<OwnedState>().pointer_down = true;
        install(&mut tree, &[(2, 10), (1, 10), (1, 30)]);
        let children = &tree.children[0].children;
        assert_eq!(*children[0].state.downcast_ref::<usize>(), 2);
        assert_eq!(*children[1].state.downcast_ref::<usize>(), 0);
        assert!(matches!(children[2].state, widget::tree::State::None));
        assert!(tree.state.downcast_ref::<OwnedState>().cancel);
        install(&mut tree, &[]);
        assert!(tree.children[0].children.is_empty());
        assert!(!tree.state.downcast_ref::<OwnedState>().blocked);
    }

    #[test]
    fn reordering_and_removing_rows_retires_real_presses_without_losing_subsequent_clicks() {
        use crate::test_support::widgets::{InputHarness, pointer_event, renderer};
        let controls = |rows: &[bool]| {
            let mut keys = Keys::new("Grid");
            let mut grid = iced::widget::Grid::new()
                .height(Length::Shrink)
                .responsive_columns(80.0, 2);
            for &row in rows {
                keys.push(1, row);
                grid = grid.push(
                    iced::widget::button(iced::widget::space())
                        .width(Length::Fill)
                        .height(32)
                        .on_press(row),
                );
            }
            keys.mount(grid.into())
        };
        let renderer = renderer();
        let left = iced::Point::new(8.0, 8.0);
        let right = iced::Point::new(108.0, 8.0);
        for touch in [false, true] {
            let mut input = InputHarness::new(controls(&[false, true]), &renderer);
            let send = |input: &mut InputHarness<'_>, pressed, point| {
                input.send(
                    pointer_event(pressed, touch, point),
                    mouse::Cursor::Available(point),
                )
            };
            assert!(send(&mut input, true, left).is_empty());
            input.replace(controls(&[true, false]));
            assert!(send(&mut input, false, right).is_empty());
            assert!(send(&mut input, true, right).is_empty());
            input.replace(controls(&[false, false]));
            let mut messages = Vec::new();
            let mut shell = crate::test_support::widgets::shell(&mut messages);
            for _ in 0..2 {
                report(&mut shell, |_| {
                    assert!(send(&mut input, false, right).is_empty())
                });
            }
            assert!(matches!(
                messages.as_slice(),
                [Message::DuplicateKey {
                    component: "Grid",
                    site: 1
                }]
            ));
            input.replace(controls(&[false, true]));
            assert!(send(&mut input, true, left).is_empty());
            input.replace(controls(&[]));
            assert!(send(&mut input, false, left).is_empty());
            input.replace(controls(&[true]));
            assert!(send(&mut input, true, left).is_empty());
            assert_eq!(send(&mut input, false, left), [true]);
        }
    }

    #[test]
    fn a_drag_survives_identical_keys_and_discards_terminal_messages_on_reorder_or_duplicate() {
        use crate::test_support::widgets::{InputHarness, pointer_event, renderer};
        let sliders = |order: [bool; 2]| {
            let mut keys = Keys::new("Sliders");
            let mut rows = iced::widget::Column::new();
            for key in order {
                keys.push(1, key);
                rows = rows.push(iced::widget::slider(0..=100, 0, |_| true).on_release(false));
            }
            keys.mount(rows.into())
        };
        let renderer = renderer();
        let point = iced::Point::new(35., 6.);
        let cursor = mouse::Cursor::Available(point);
        for touch in [false, true] {
            for order in [[false, true], [true, false], [false, false]] {
                let mut input = InputHarness::new(sliders([false, true]), &renderer);
                assert_eq!(
                    input.send(pointer_event(true, touch, point), cursor),
                    [true]
                );
                input.replace(sliders(order));
                let terminal = input.send(pointer_event(false, touch, point), cursor);
                assert_eq!(
                    terminal.as_slice(),
                    (order == [false, true]).then_some(false).as_slice()
                );
                input.replace(sliders([false, true]));
                assert!(
                    input
                        .send(pointer_event(false, touch, point), cursor)
                        .is_empty()
                );
            }
        }
    }

    #[test]
    fn duplicate_projection_keeps_last_valid_tree_and_blocks_input_until_recovery() {
        let mut tree = widget::Tree::empty();
        install(&mut tree, &[(1, 10), (1, 10)]);
        assert!(tree.state.downcast_ref::<OwnedState>().blocked);
        assert!(tree.children[0].children.is_empty());
        install(&mut tree, &[(1, 12), (1, 14)]);
        install(&mut tree, &[(1, 17), (1, 17), (1, 22)]);
        let state = tree.state.downcast_ref::<OwnedState>();
        assert!(state.blocked);
        assert_eq!(state.keys.count, 2);
        assert_eq!(tree.children[0].children.len(), 2);
        install(&mut tree, &[(1, 12)]);
        assert!(!tree.state.downcast_ref::<OwnedState>().blocked);
        assert_eq!(tree.children[0].children.len(), 1);
    }
}
