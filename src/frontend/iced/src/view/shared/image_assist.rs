use crate::fluent_theme::Element;
use crate::generated::*;
use iced::widget::{button, checkbox, column, container, row, slider, text};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum ClickTool { Navigate, Pick, Seed(AssistSeedOperation) }

impl Default for ClickTool {
    fn default() -> Self { Self::Navigate }
}

// A retained input writes only the field the user touched. This also lets a
// native pick or seed complete before the editor applies a later slider edit.
#[derive(Clone)]
pub(crate) struct RecipeEdit {
    slider: Option<(&'static str, &'static str)>,
    write: std::sync::Arc<dyn Fn(&mut ImageAssistRecipe) + Send + Sync>,
}

impl std::fmt::Debug for RecipeEdit {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("RecipeEdit").field("slider", &self.slider).finish_non_exhaustive()
    }
}

impl RecipeEdit {
    pub(crate) fn apply(&self, recipe: &mut ImageAssistRecipe) { (self.write)(recipe); }
}

#[derive(Debug, Clone)]
pub(crate) enum Change { Recipe(RecipeEdit), Invert(bool), Opacity(f32) }

impl Change {
    pub(crate) fn continues_slider(&self, previous: &Self) -> bool {
        match (self, previous) {
            (Self::Opacity(_), Self::Opacity(_)) => true,
            (Self::Recipe(a), Self::Recipe(b)) => a.slider.is_some() && a.slider == b.slider,
            _ => false,
        }
    }
}

#[derive(Debug, Clone)]
pub(crate) enum Message { Edit(Change), Finish, ClickTool(ClickTool), Undo, Redo }

pub(crate) fn recipe_field(slider: Option<(&'static str, &'static str)>, write: impl Fn(&mut ImageAssistRecipe) + Send + Sync + 'static) -> Message {
    Message::Edit(Change::Recipe(RecipeEdit { slider, write: std::sync::Arc::new(write) }))
}

pub(crate) fn choice<'a, M: Clone + 'a>(id: String, label: impl Into<String>, selected: bool, action: Option<M>) -> Element<'a, M> {
    container(button(text(label.into())).style(if selected { crate::fluent_theme::button_primary } else { crate::fluent_theme::button_secondary }).on_press_maybe(action)).id(id).into()
}

pub(crate) fn scalar<'a, M: Clone + 'a>(id: String, label: &str, value: f32, bounds: std::ops::RangeInclusive<f32>, step: f32, change: impl Fn(f32) -> M + 'a, release: M) -> Element<'a, M> {
    let field: Element<'a, M> = if bounds.start() < bounds.end() {
        slider(bounds, value, change).step(step).on_release(release).into()
    } else { text(format!("{value:.2}")).into() };
    column![text(format!("{label} · {value:.2}")), container(field).id(id)].into()
}

pub(crate) fn bounds(constraint: SettingsLeafConstraint) -> std::ops::RangeInclusive<f32> {
    constraint.minimum.expect("native lower bound") as f32 ..= constraint.maximum.expect("native upper bound") as f32
}

pub(crate) struct Editor<'a> {
    pub id: String,
    pub recipe: &'a ImageAssistRecipe,
    pub inverted: bool,
    pub opacity: f32,
    pub opacity_bounds: SettingsLeafConstraint,
    pub opacity_enabled: bool,
    pub tool: ClickTool,
    pub can_click: bool,
    pub can_redo: bool,
}

impl<'a> Editor<'a> {
    pub fn view(self) -> Element<'static, Message> {
        let recipe = self.recipe;
        let id = |part: &str| format!("{}.{}", self.id, part);
        let click = |name: &str, label: &str, tool: ClickTool, enabled:bool| choice(id(name), label, self.tool == tool, enabled.then_some(Message::ClickTool(tool)));
        let swatch = crate::presentation_surface::labels::class_color(&recipe.color.swatch);
        let mut fields = column![
            container(checkbox(recipe.color.enabled).label("Color eligibility").on_toggle(move |enabled| recipe_field(None,move |r| r.color.enabled = enabled))).id(id("color")),
            row![container(text("     ")).style(move |_| iced::widget::container::Style::default().background(swatch)), text(format!("H {:.1}°   S {:.2}   V {:.2}",recipe.color.swatch.hue,recipe.color.swatch.saturation,recipe.color.swatch.value))].spacing(6),
            row![click("navigate","Navigate",ClickTool::Navigate,true), click("pick","Pick clean color",ClickTool::Pick,self.can_click)].spacing(4).wrap(),
        ].spacing(6);
        if recipe.color.enabled {
            for (name, title, part) in [("core.minus", "Core −", 0), ("core.plus", "Core +", 1), ("outer.minus", "Outer −", 2), ("outer.plus", "Outer +", 3)] {
                let selection = &recipe.color;
                let (core, outer) = if part % 2 == 0 { (&selection.coreminus, &selection.outerminus) } else { (&selection.coreplus, &selection.outerplus) };
                for (channel, constraint, get, set) in [
                    ("Hue", constraint_annotationcolorhue(), (|c: &AnnotationColor| c.hue) as fn(&AnnotationColor)->f32, (|c: &mut AnnotationColor,v| c.hue=v) as fn(&mut AnnotationColor,f32)),
                    ("Saturation", constraint_annotationcolorsaturation(), |c| c.saturation, |c,v| c.saturation=v),
                    ("Value", constraint_annotationcolorvalue(), |c| c.value, |c,v| c.value=v),
                ] {
                    let range = bounds(constraint);
                    let (value, range) = if part < 2 { (get(core), range.start().to_owned()..=get(outer)) } else { (get(outer), get(core)..=*range.end()) };
                    fields = fields.push(scalar(id(&format!("{name}.{channel}")), &format!("{title} {channel}"), value, range, if channel == "Hue" { 1.0 } else { 0.01 }, move |v| recipe_field(Some((name,channel)),move |r| set(match part { 0 => &mut r.color.coreminus, 1 => &mut r.color.coreplus, 2 => &mut r.color.outerminus, _ => &mut r.color.outerplus },v)), Message::Finish));
                }
            }
        }
        let mut edges = row![].spacing(4);
        for &algorithm in ASSIST_EDGE_ALGORITHM_VALUES {
            edges = edges.push(choice(id(&format!("edge.{algorithm:?}")), format!("{algorithm:?}"), recipe.edge.algorithm == algorithm, Some(recipe_field(None,move |r| {
                r.edge.algorithm=algorithm;
                let kernels=assist_edge_kernels(algorithm);
                if !kernels.contains(&r.edge.kernel) { r.edge.kernel=kernels[0]; }
                if algorithm == AssistEdgeAlgorithm::Canny { r.edge.low=r.edge.low.min(r.edge.high); }
            }))));
        }
        fields = fields.push(text("Edge barriers")).push(edges.wrap());
        if recipe.edge.algorithm != AssistEdgeAlgorithm::Bypass {
            let mut kernels = row![text("Kernel")].spacing(4);
            for &kernel in assist_edge_kernels(recipe.edge.algorithm) {
                kernels=kernels.push(choice(id(&format!("kernel.{kernel}")),format!("{kernel} × {kernel}"), recipe.edge.kernel==kernel,Some(recipe_field(None,move |r|r.edge.kernel=kernel))));
            }
            fields=fields.push(kernels.wrap()).push(scalar(id("smoothing"),"Smoothing radius",f32::from(recipe.edge.smoothing),bounds(constraint_assistedgeselectionsmoothing()),1.0,move |v|recipe_field(Some(("smoothing","")),move |r|r.edge.smoothing=v as u8),Message::Finish));
            let mut high=bounds(constraint_assistedgeselectionhigh());
            let canny=recipe.edge.algorithm==AssistEdgeAlgorithm::Canny;
            if canny {
                fields=fields.push(scalar(id("low"),"Low threshold",recipe.edge.low,*bounds(constraint_assistedgeselectionlow()).start()..=recipe.edge.high,0.01,move |v|recipe_field(Some(("low","")),move |r|r.edge.low=v),Message::Finish));
                high=recipe.edge.low..=*high.end();
            }
            fields=fields.push(scalar(id("high"),if canny {"High threshold"} else {"Magnitude threshold"},recipe.edge.high,high,0.01,move |v|recipe_field(Some(("high","")),move |r|r.edge.high=v),Message::Finish));
        }
        fields=fields.push(container(checkbox(recipe.connected).label("Connected selection").on_toggle(move |v|recipe_field(None,move |r|r.connected=v))).id(id("connected")));
        if recipe.connected {
            let connectivity = ASSIST_CONNECTIVITY_VALUES.iter().fold(row![].spacing(4),|row,&v| row.push(choice(id(&format!("connect.{v:?}")),match v {AssistConnectivity::Four=>"4 neighbors", AssistConnectivity::Eight=>"8 neighbors"},recipe.connectivity==v,Some(recipe_field(None,move |r|r.connectivity=v)))));
            let mut seeds=row![].spacing(4);
            for &op in ASSIST_SEED_OPERATION_VALUES {
                seeds=seeds.push(click(&format!("seed.{op:?}"),&format!("{op:?} seed"),ClickTool::Seed(op),self.can_click && (recipe.color.enabled || recipe.edge.algorithm != AssistEdgeAlgorithm::Bypass) && recipe.seeds.len() < constraint_imageassistrecipeseeds().maximum_items as usize));
            }
            fields=fields.push(connectivity).push(seeds.wrap()).push(row![choice(id("undo"),"Undo seed",false,(!recipe.seeds.is_empty()).then_some(Message::Undo)),choice(id("redo"),"Redo seed",false,self.can_redo.then_some(Message::Redo))].spacing(4));
            for (i,seed) in recipe.seeds.iter().enumerate() { fields=fields.push(text(format!("{} · {:?} ({}, {})",i+1,seed.operation,seed.x,seed.y))); }
        }
        let mut morphology=row![].spacing(4);
        for &v in ASSIST_MORPHOLOGY_VALUES {
            morphology=morphology.push(choice(id(&format!("morph.{v:?}")),format!("{v:?}"),recipe.morphology==v,Some(recipe_field(None,move |r| { r.morphology=v; if v!=AssistMorphology::None { r.radius=r.radius.max(1); } }))));
        }
        fields=fields.push(text("Morphology")).push(morphology.wrap());
        if recipe.morphology!=AssistMorphology::None {
            fields=fields.push(scalar(id("radius"),"Radius (px)", f32::from(recipe.radius),1.0..=*bounds(constraint_imageassistreciperadius()).end(),1.0,move |v|recipe_field(Some(("radius","")),move |r|r.radius=v as u16),Message::Finish));
        }
        fields=fields.push(container(checkbox(self.inverted).label("Invert selection inside domain").on_toggle(|v|Message::Edit(Change::Invert(v)))).id(id("inverted")));
        if self.opacity_enabled {
            fields=fields.push(scalar(id("opacity"),"Preview opacity",self.opacity,bounds(self.opacity_bounds),0.01,|v|Message::Edit(Change::Opacity(v)),Message::Finish));
        }
        fields.into()
    }
}
