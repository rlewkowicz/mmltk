use std::collections::BTreeSet;
use std::fmt::Write as _;
use std::fs;
use std::io;
use std::path::PathBuf;

fn require(condition: bool, detail: &'static str) -> io::Result<()> {
    condition
        .then_some(())
        .ok_or_else(|| io::Error::other(detail))
}

fn validate_recipe_edits() -> io::Result<()> {
    use TrainRecipeCatalogRelationField as Field;
    use TrainRecipeSettingsEdit as Edit;
    use mmltk_browser_app::application_codec::{IntoApplicationValue, Value};
    use mmltk_browser_app::generated::*;
    let edits = [
        (Field::Lr, Edit::Lr(0.375), "lr"),
        (Field::LrEncoder, Edit::LrEncoder(0.375), "lr_encoder"),
        (
            Field::LrComponentDecay,
            Edit::LrComponentDecay(0.375),
            "lr_component_decay",
        ),
        (
            Field::EncoderLayerDecay,
            Edit::EncoderLayerDecay(0.375),
            "encoder_layer_decay",
        ),
        (Field::Momentum, Edit::Momentum(0.375), "momentum"),
        (Field::WeightDecay, Edit::WeightDecay(0.375), "weight_decay"),
        (
            Field::WarmupEpochs,
            Edit::WarmupEpochs(0.375),
            "warmup_epochs",
        ),
        (
            Field::WarmupMomentum,
            Edit::WarmupMomentum(0.375),
            "warmup_momentum",
        ),
        (
            Field::LrMinFactor,
            Edit::LrMinFactor(0.375),
            "lr_min_factor",
        ),
        (Field::LrDrop, Edit::LrDrop(9), "lr_drop"),
        (
            Field::LrScheduler,
            Edit::LrScheduler(TrainLrSchedulerKind::Cosine),
            "lr_scheduler",
        ),
        (Field::Nesterov, Edit::Nesterov(true), "nesterov"),
        (
            Field::WarmupBiasLr,
            Edit::WarmupBiasLr(0.375),
            "warmup_bias_lr",
        ),
    ];
    require(
        edits.len() == TRAIN_RECIPE_CATALOG_RELATION.len()
            && edits
                .iter()
                .map(|(_, _, name)| *name)
                .collect::<BTreeSet<_>>()
                == TRAIN_RECIPE_CATALOG_RELATION
                    .iter()
                    .map(|fact| fact.source_path)
                    .collect(),
        "typed recipe edits must cover every reflected relation member",
    )?;
    let mut settings = application_snapshot_defaults()
        .map_err(io::Error::other)?
        .into_iter()
        .find_map(|fact| match fact.value {
            ApplicationSnapshot::Settings(state) => Some(state.settingsstate),
            _ => None,
        })
        .ok_or_else(|| io::Error::other("missing settings default"))?;
    let selector = constraint_workflowstrainrequestrecipeoptimizer().stable_field_id;
    for id in std::iter::once(selector).chain(
        TRAIN_RECIPE_CATALOG_RELATION
            .iter()
            .map(|entry| entry.stable_field_id),
    ) {
        let value = read_settings_field(&settings, id)
            .map_err(|_| io::Error::other("recipe field must be readable"))?;
        require(
            SETTINGS_LEAVES
                .iter()
                .any(|leaf| leaf.stable_field_id == id && leaf.mutable_leaf)
                && apply_settings_field(&mut settings, id, value)
                    == Err(SettingsFieldApplyError::ImmutableField),
            "recipe wire updates must use grouped draft edits",
        )?;
    }
    for catalog in TRAIN_RECIPE_CATALOG {
        let mut model = settings.workflows.train.request.recipe.clone();
        Edit::Optimizer(catalog.optimizer).apply(&mut model);
        let selection = edit_relation_workflowstrainrequestrecipe(
            &mut settings,
            Edit::Optimizer(catalog.optimizer),
        );
        require(
            selection
                .into_iter()
                .map(SettingsChange::into_wire)
                .collect::<Vec<_>>()
                == vec![update_workflowstrainrequestrecipeoptimizer(
                    catalog.optimizer,
                )]
                && model == settings.workflows.train.request.recipe,
            "recipe selector projections disagree",
        )?;
        let defaults = model.clone();
        for (field, edit, name) in &edits {
            edit.clone().apply(&mut model);
            let updates = edit_relation_workflowstrainrequestrecipe(&mut settings, edit.clone());
            let relation = TRAIN_RECIPE_CATALOG_RELATION
                .iter()
                .find(|fact| fact.source_path == *name)
                .unwrap();
            let Value::Object(values) = model.clone().into_application_value() else {
                return Err(io::Error::other("recipe must be an object"));
            };
            let value = &values
                .iter()
                .find(|(key, _)| key.as_str() == *name)
                .unwrap()
                .1;
            require(
                model == settings.workflows.train.request.recipe
                    && model.overrides.overridden(*field)
                    && updates.len() == 1
                    && updates[0].field.path == relation.destination_path
                    && updates[0].value == *value,
                "typed recipe edits must preserve their rooted native value and override",
            )?;
            Edit::Clear(*field).apply(&mut model);
            let cleared =
                edit_relation_workflowstrainrequestrecipe(&mut settings, Edit::Clear(*field));
            require(
                model == defaults
                    && model == settings.workflows.train.request.recipe
                    && !model.overrides.overridden(*field)
                    && cleared.len() == 1
                    && cleared[0].field.path == relation.destination_path
                    && cleared[0].value == Value::Null,
                "recipe clear must restore only its selected catalog field",
            )?;
        }
        for (_, edit, _) in &edits {
            edit.clone().apply(&mut model);
            edit_relation_workflowstrainrequestrecipe(&mut settings, edit.clone());
        }
        Edit::Reset.apply(&mut model);
        let reset = edit_relation_workflowstrainrequestrecipe(&mut settings, Edit::Reset);
        require(
            model == defaults
                && settings.workflows.train.request.recipe == defaults
                && reset.len() == TRAIN_RECIPE_CATALOG_RELATION.len()
                && reset
                    .iter()
                    .zip(TRAIN_RECIPE_CATALOG_RELATION)
                    .all(|(update, fact)| {
                        update.field.path == fact.destination_path && update.value == Value::Null
                    }),
            "recipe reset must retain the optimizer and clear every reflected override",
        )?;
    }
    let constraints = [
        constraint_trainmodelsettingsseed(),
        constraint_trainmodelsettingscoefficient(),
        constraint_trainlaneconfigurationmergerounds(),
    ];
    require(
        constraints
            .iter()
            .all(|constraint| constraint.stable_field_id != 0)
            && constraints
                .iter()
                .map(|constraint| constraint.stable_field_id)
                .collect::<BTreeSet<_>>()
                .len()
                == constraints.len()
            && constraints[1].minimum == Some(0.0)
            && constraints[1].finite
            && constraints[2].minimum == Some(1.0),
        "lane controls require distinct canonical lowercase value constraints",
    )
}

fn validate_generated_surfaces() -> io::Result<()> {
    use mmltk_browser_app::generated as schema;
    validate_recipe_edits()?;
    validate_live_controls()?;
    let request_ids: BTreeSet<_> = mmltk_browser_app::generated::APPLICATION_REQUEST_FIELDS
        .iter()
        .map(|field| field.field_id)
        .collect();
    require(
        !request_ids.is_empty()
            && request_ids.len() == mmltk_browser_app::generated::APPLICATION_REQUEST_FIELDS.len()
            && !request_ids.contains(&0)
            && mmltk_browser_app::generated::APPLICATION_REQUEST_FIELDS
                .iter()
                .all(|field| field.endpoint_id != 0),
        "generated request-field identities are invalid",
    )?;
    let settings_ids: BTreeSet<_> = mmltk_browser_app::generated::SETTINGS_LEAVES
        .iter()
        .map(|field| field.stable_field_id)
        .collect();
    require(
        !settings_ids.is_empty()
            && settings_ids.len() == mmltk_browser_app::generated::SETTINGS_LEAVES.len()
            && !settings_ids.contains(&0)
            && schema::SETTINGS_EDIT_CAPACITY
                == schema::SETTINGS_LEAVES
                    .iter()
                    .filter(|leaf| leaf.mutable_leaf)
                    .count()
            && schema::SETTINGS_LEAVES.iter().all(|leaf| {
                !leaf.path.is_empty()
                    && (!leaf.finite
                        || leaf
                            .minimum
                            .into_iter()
                            .chain(leaf.maximum)
                            .all(f64::is_finite))
                    && leaf
                        .minimum
                        .zip(leaf.maximum)
                        .is_none_or(|(minimum, maximum)| minimum <= maximum)
                    && (leaf.maximum_bytes == 0 || leaf.minimum_bytes <= leaf.maximum_bytes)
                    && mmltk_browser_app::generated::REFLECTED_FIELD_FACTS
                        .iter()
                        .any(|field| {
                            leaf.owner == field.declaration_owner
                                && leaf.member == field.name
                                && leaf.catalog_provider == field.catalog_provider
                                && leaf.finite == field.finite
                                && leaf.minimum == field.minimum
                                && leaf.maximum == field.maximum
                                && leaf.minimum_bytes == field.min_bytes
                                && leaf.maximum_bytes == field.max_bytes
                                && leaf.maximum_items == field.max_items
                        })
            }),
        "generated settings identities are invalid",
    )?;
    let grid = schema::settings_access::field_workflows::field_explore::field_grid_width::FIELD;
    require(
        grid.id == 581885103471158733
            && grid.leaf.path == "workflows.explore.grid_width"
            && grid.constraint == schema::constraint_workflowsexploregridwidth()
            && grid.constraint == grid.leaf.constraint()
            && grid.constraint.minimum == Some(1.0)
            && grid.constraint.maximum == Some(99.0),
        "grid width field and named constraint disagree",
    )?;
    let update = mmltk_browser_app::generated::update_currentview(
        mmltk_browser_app::generated::default_currentview().map_err(io::Error::other)?,
    );
    require(
        mmltk_browser_app::generated::SETTINGS_LEAVES
            .iter()
            .any(|leaf| leaf.mutable_leaf && leaf.path == update.path),
        "generated settings helper does not name a canonical mutable leaf",
    )?;
    for dialog in mmltk_browser_app::generated::FILE_DIALOGS {
        let mmltk_browser_app::generated::FileDialogFact {
            stable_field_id,
            title,
            filter,
            pattern,
            field_path,
            workflows,
            mode: _,
        } = *dialog;
        let leaf = mmltk_browser_app::generated::SETTINGS_LEAVES
            .iter()
            .find(|leaf| leaf.stable_field_id == stable_field_id);
        require(
            leaf.is_some_and(|leaf| {
                leaf.has_file_dialog
                    && leaf.path == field_path
                    && leaf.workflows == workflows
                    && !title.is_empty()
                    && !filter.is_empty()
                    && !pattern.is_empty()
            }),
            "generated file-dialog projection does not match its settings leaf",
        )?;
    }
    require(
        !mmltk_browser_app::generated::FILE_DIALOGS.is_empty(),
        "generated file-dialog projection is empty",
    )?;
    let dialog_ids: BTreeSet<_> = schema::FILE_DIALOGS
        .iter()
        .map(|dialog| dialog.stable_field_id)
        .collect();
    require(
        dialog_ids.len() == schema::FILE_DIALOGS.len()
            && dialog_ids
                == schema::SETTINGS_LEAVES
                    .iter()
                    .filter(|leaf| leaf.has_file_dialog)
                    .map(|leaf| leaf.stable_field_id)
                    .collect(),
        "file-dialog projection is incomplete",
    )?;
    let artifact_ids: BTreeSet<_> = schema::MODEL_ARTIFACT_DIALOGS
        .iter()
        .map(|dialog| (dialog.stable_field_id, dialog.field_path))
        .collect();
    require(
        !artifact_ids.is_empty() && artifact_ids.len() == schema::MODEL_ARTIFACT_DIALOGS.len(),
        "model-artifact identities are duplicated",
    )?;
    for dialog in schema::MODEL_ARTIFACT_DIALOGS {
        let (view, request) = match dialog.target.workflow {
            schema::FeatureId::Train => ("train", "train.request"),
            schema::FeatureId::Validate => ("validate", "validate.request"),
            schema::FeatureId::Predict => ("predict", "predict.request"),
            schema::FeatureId::Live => ("live", "live.request"),
            schema::FeatureId::Export => ("export_state", "export_state"),
            _ => return Err(io::Error::other("unexpected model workflow")),
        };
        let resolution = if view == "export_state" {
            "model_resolution"
        } else {
            "resolution"
        };
        let mut expected = vec![
            format!("workflows.{view}.model_source"),
            format!("workflows.{view}.model_input"),
            format!("workflows.{request}.preset_name"),
            format!("workflows.{request}.{resolution}"),
            format!("workflows.{request}.class_layout_path"),
        ];
        if view == "train" {
            expected.push("workflows.train.request.from_scratch".to_owned());
        }
        require(
            dialog
                .key_fields
                .all()
                .map(|id| {
                    schema::SETTINGS_LEAVES
                        .iter()
                        .find(|leaf| leaf.stable_field_id == id)
                        .map(|leaf| leaf.path)
                })
                .eq(expected.iter().map(|path| Some(path.as_str()))),
            "model key settings differ from the expected editable fields or order",
        )?;
        require(
            dialog.key_fields.fromscratch.is_some()
                == (dialog.target.workflow == schema::FeatureId::Train),
            "constant model selection fields must not identify editable settings",
        )?;
        require(
            dialog.target.stableid == dialog.stable_field_id
                && !dialog.dialog.title.is_empty()
                && !dialog.dialog.filter.is_empty()
                && !dialog.dialog.pattern.is_empty()
                && schema::SETTINGS_LEAVES.iter().any(|leaf| {
                    leaf.stable_field_id == dialog.stable_field_id && leaf.path == dialog.field_path
                })
                && dialog
                    .key_fields
                    .all()
                    .into_iter()
                    .all(|id| settings_ids.contains(&id))
                && schema::MODEL_SELECTION_COMPATIBILITY_CATALOG
                    .iter()
                    .any(|row| {
                        row.workflow == dialog.target.workflow
                            && row.input == dialog.target.input
                            && row.artifactfieldpath == dialog.field_path
                    }),
            "model-artifact relation does not identify canonical settings",
        )?;
    }
    require(
        schema::MODEL_SELECTION_COMPATIBILITY_CATALOG
            .iter()
            .all(|row| {
                schema::MODEL_ARTIFACT_DIALOGS
                    .iter()
                    .filter(|dialog| {
                        row.workflow == dialog.target.workflow
                            && row.input == dialog.target.input
                            && row.artifactfieldpath == dialog.field_path
                    })
                    .count()
                    == 1
            }),
        "model-artifact dialog projection is incomplete",
    )?;
    let provider_ids: BTreeSet<_> = mmltk_browser_app::generated::CATALOG_PROVIDERS
        .iter()
        .map(|provider| provider.stable_id)
        .collect();
    require(
        !provider_ids.is_empty()
            && provider_ids.len() == mmltk_browser_app::generated::CATALOG_PROVIDERS.len()
            && mmltk_browser_app::generated::CATALOG_PROVIDERS
                .iter()
                .all(|provider| {
                    provider.stable_id != 0
                        && !provider.identity.is_empty()
                        && !provider.row_type.is_empty()
                        && provider.row_count
                            == mmltk_browser_app::generated::CATALOG_ROWS
                                .iter()
                                .filter(|row| row.provider_id == provider.stable_id)
                                .count()
                }),
        "generated catalog projection is invalid",
    )?;
    let row_ids: BTreeSet<_> = mmltk_browser_app::generated::CATALOG_ROWS
        .iter()
        .map(|row| row.stable_id)
        .collect();
    require(
        !row_ids.is_empty()
            && row_ids.len() == mmltk_browser_app::generated::CATALOG_ROWS.len()
            && mmltk_browser_app::generated::CATALOG_ROWS
                .iter()
                .all(|row| row.stable_id != 0 && !row.key.is_empty()),
        "generated catalog row identities are invalid",
    )?;
    let typed_rows = mmltk_browser_app::generated::application_catalog_rows();
    require(
        typed_rows.len() == mmltk_browser_app::generated::CATALOG_ROWS.len()
            && typed_rows
                .iter()
                .map(|row| row.stable_id)
                .collect::<BTreeSet<_>>()
                == row_ids,
        "generated typed catalog rows are incomplete",
    )?;
    for row in typed_rows {
        use mmltk_browser_app::application_codec::IntoApplicationValue as _;
        let decoded = mmltk_browser_app::generated::decode_application_catalog_row(
            row.provider_id,
            row.value.clone().into_application_value(),
        )
        .map_err(io::Error::other)?;
        require(
            decoded == row.value
                && mmltk_browser_app::generated::CATALOG_ROWS
                    .iter()
                    .any(|fact| {
                        fact.provider_id == row.provider_id
                            && fact.stable_id == row.stable_id
                            && fact.key == row.key
                    }),
            "generated typed catalog row failed codec projection",
        )?;
    }
    let defaults =
        mmltk_browser_app::generated::application_settings_defaults().map_err(io::Error::other)?;
    require(
        defaults.len() == mmltk_browser_app::generated::SETTINGS_LEAVES.len()
            && defaults
                .iter()
                .map(|default| default.stable_field_id)
                .collect::<BTreeSet<_>>()
                == settings_ids
            && defaults
                .iter()
                .zip(schema::SETTINGS_LEAVES)
                .all(|(default, leaf)| {
                    leaf.stable_field_id == default.stable_field_id && leaf.path == default.path
                }),
        "generated typed settings defaults are incomplete",
    )?;
    require(
        !mmltk_browser_app::generated::TRAIN_RECIPE_CATALOG_RELATION.is_empty()
            && mmltk_browser_app::generated::TRAIN_RECIPE_CATALOG_RELATION
                .iter()
                .all(|relation| {
                    relation.stable_field_id != 0
                        && !relation.source_path.is_empty()
                        && relation
                            .destination_path
                            .starts_with("workflows.train.request.")
                        && mmltk_browser_app::generated::SETTINGS_LEAVES
                            .iter()
                            .any(|leaf| {
                                leaf.stable_field_id == relation.stable_field_id
                                    && leaf.path == relation.destination_path
                            })
                })
            && mmltk_browser_app::generated::SETTINGS_LEAVES
                .iter()
                .all(|leaf| !leaf.path.contains("recipe_overrides")),
        "generated Train relation or opaque settings containment is invalid",
    )?;
    let recipe_provider = schema::CATALOG_PROVIDERS
        .iter()
        .find(|provider| provider.name == "TrainRecipeCatalog")
        .ok_or_else(|| io::Error::other("missing recipe catalog"))?;
    let selectors: BTreeSet<_> = schema::SETTINGS_LEAVES
        .iter()
        .filter(|leaf| leaf.catalog_provider == Some(recipe_provider.name))
        .map(|leaf| leaf.member)
        .collect();
    let recipe_members: BTreeSet<_> = schema::REFLECTED_FIELD_FACTS
        .iter()
        .filter(|field| field.owner == recipe_provider.row_type && !selectors.contains(field.name))
        .map(|field| field.name)
        .collect();
    let relation_sources: BTreeSet<_> = schema::TRAIN_RECIPE_CATALOG_RELATION
        .iter()
        .map(|relation| relation.source_path)
        .collect();
    let relation_destinations: BTreeSet<_> = schema::TRAIN_RECIPE_CATALOG_RELATION
        .iter()
        .map(|relation| relation.stable_field_id)
        .collect();
    require(
        !selectors.is_empty()
            && !recipe_members.is_empty()
            && relation_sources == recipe_members
            && relation_sources.len() == schema::TRAIN_RECIPE_CATALOG_RELATION.len()
            && relation_destinations.len() == relation_sources.len(),
        "recipe relation does not cover its canonical row members",
    )?;
    let snapshot_defaults =
        mmltk_browser_app::generated::application_snapshot_defaults().map_err(io::Error::other)?;
    let snapshots: Vec<_> = snapshot_defaults
        .iter()
        .map(|default| default.value.clone())
        .collect();
    require(
        mmltk_browser_app::generated::application_bootstrap_complete(&snapshots),
        "generated application bootstrap defaults are incomplete",
    )?;
    let mut missing = snapshots.clone();
    missing.pop();
    require(
        schema::application_snapshots_unique(&missing)
            && !schema::application_bootstrap_complete(&missing),
        "generated bootstrap completeness accepted a missing snapshot",
    )?;
    require(
        snapshots.len() >= 2,
        "bootstrap fixture needs distinct snapshot owners",
    )?;
    let mut duplicate = snapshots;
    duplicate[0] = duplicate[1].clone();
    require(
        !schema::application_snapshots_unique(&duplicate)
            && !schema::application_bootstrap_complete(&duplicate),
        "generated bootstrap completeness accepted a duplicate snapshot",
    )?;
    let request_defaults =
        mmltk_browser_app::generated::application_request_defaults().map_err(io::Error::other)?;
    require(
        request_defaults.len() == mmltk_browser_app::generated::APPLICATION_REQUEST_FIELDS.len()
            && request_defaults
                .iter()
                .map(|default| default.field_id)
                .collect::<BTreeSet<_>>()
                == request_ids
            && request_defaults.iter().all(|default| {
                mmltk_browser_app::generated::APPLICATION_REQUEST_FIELDS
                    .iter()
                    .any(|field| {
                        field.endpoint_id == default.endpoint_id
                            && field.field_id == default.field_id
                    })
            }),
        "generated typed request defaults are incomplete",
    )?;
    let snapshot_ids: BTreeSet<_> = snapshot_defaults
        .iter()
        .map(|default| default.system_id)
        .collect();
    require(
        !snapshot_ids.is_empty()
            && snapshot_ids.len() == snapshot_defaults.len()
            && !snapshot_ids.contains(&0),
        "generated typed snapshot defaults are invalid",
    )?;
    require(
        mmltk_browser_app::generated::REFLECTED_FIELD_FACTS
            .iter()
            .any(|field| field.catalog_provider == Some("RfdetrPresetCatalog"))
            && mmltk_browser_app::generated::REFLECTED_FIELD_FACTS
                .iter()
                .any(|field| field.progress.is_some()),
        "generated reflected metadata projection is incomplete",
    )
}

fn validate_server_fixture() -> Result<(), Box<dyn std::error::Error>> {
    use mmltk_browser_app::generated::{ApplicationEvent, ApplicationReply, ApplicationSnapshot};
    use mmltk_browser_app::protocol::ServerRecord;

    let bytes = fs::read(env!("MMLTK_PROTOCOL_V17_SERVER_FIXTURE_PATH"))?;
    let mut records = Vec::new();
    let mut kinds = BTreeSet::new();
    let mut cursor = 0_usize;
    while cursor < bytes.len() {
        require(cursor + 4 <= bytes.len(), "truncated native fixture header")?;
        let size = u32::from_be_bytes(bytes[cursor..cursor + 4].try_into()?) as usize;
        cursor += 4;
        require(
            cursor + size <= bytes.len(),
            "truncated native fixture record",
        )?;
        let envelope = mmltk_browser_app::protocol::decode_envelope(&bytes[cursor..cursor + size])?;
        let kind = generated::ServerRecordKind::parse(envelope.kind.as_bytes())
            .ok_or("native server discriminator missing")?;
        kinds.insert(kind.wire_name());
        records.push(mmltk_browser_app::protocol::decode_server(
            &bytes[cursor..cursor + size],
        )?);
        cursor += size;
    }
    require(records.len() >= 8, "native fixture record count changed")?;
    require(
        matches!(&records[7], ServerRecord::IntegrationControl(record)
            if record.receipt.kind == generated::IntegrationControlKind::Advance && record.receipt.sequence == 2),
        "native integration advance fixture changed",
    )?;
    require(
        kinds.len() == generated::ServerRecordKind::ALL.len()
            && generated::ServerRecordKind::ALL.iter().all(|kind| {
                let root = kind.reflected_preflight();
                kinds.contains(kind.wire_name())
                    && root.max_collection_items()
                        == match kind {
                            generated::ServerRecordKind::Bootstrap
                            | generated::ServerRecordKind::IntentReply => 4,
                            generated::ServerRecordKind::SystemEvent => 6,
                            generated::ServerRecordKind::InteractionRejected => 3,
                            generated::ServerRecordKind::IntegrationControl => 2,
                        }
                    && generated::ServerRecordKind::parse(kind.wire_name().as_bytes())
                        == Some(*kind)
            }),
        "generated discriminator does not cover the complete native fixture",
    )?;
    require(
        generated::ServerRecordKind::parse(b"UnknownServerRecord").is_none(),
        "unknown server discriminator accepted",
    )?;
    require(
        matches!(&records[4], ServerRecord::InteractionRejected(record)
        if record.endpointid == generated::ENDPOINT_Annotation_Input && record.error.detail == "fixture input unavailable"),
        "native input rejection fixture changed",
    )?;
    require(
        matches!(&records[5], ServerRecord::InteractionRejected(record)
        if record.endpointid == generated::ENDPOINT_Explore_UpdateViewport && record.error.detail == "fixture unavailable"),
        "native interaction rejection fixture changed",
    )?;
    require(
        matches!(&records[6], ServerRecord::InteractionRejected(record)
        if record.error.detail.len() == generated::ReflectedRecordPath::ApplicationErrorRecord.map_child(b"detail").max_leaf_bytes()),
        "native rejection bounds changed",
    )?;
    let Some(ServerRecord::Bootstrap(bootstrap)) = records
        .iter()
        .find(|record| matches!(record, ServerRecord::Bootstrap(_)))
    else {
        return Err(io::Error::other("native Bootstrap fixture is missing").into());
    };
    require(
        bootstrap.input_epoch == 1
            && bootstrap.schema_fingerprint == mmltk_browser_app::generated::SCHEMA_FINGERPRINT
            && mmltk_browser_app::generated::application_bootstrap_complete(&bootstrap.snapshots),
        "native Bootstrap did not decode into the generated snapshot",
    )?;
    let annotation = bootstrap.snapshots.iter().find_map(|snapshot| {
        if let ApplicationSnapshot::Annotation(value) = snapshot {
            Some(value)
        } else {
            None
        }
    });
    let validation = bootstrap.snapshots.iter().find_map(|snapshot| {
        if let ApplicationSnapshot::Validation(value) = snapshot {
            Some(value)
        } else {
            None
        }
    });
    let Some(ServerRecord::IntentReply(reference)) = records.iter().find(
        |record| matches!(record, ServerRecord::IntentReply(reply) if reply.correlation == 19),
    ) else {
        return Err(io::Error::other("native named Annotation reference is missing").into());
    };
    use mmltk_browser_app::application_codec::{
        FromApplicationValue as _, IntoApplicationValue as _,
    };
    let model_reference = |correlation| -> Result<_, io::Error> {
        let Some(ServerRecord::IntentReply(reply)) = records.iter().find(
            |record| matches!(record, ServerRecord::IntentReply(reply) if reply.correlation == correlation),
        ) else { return Err(io::Error::other("native model projection pair is missing")); };
        reply
            .result
            .clone()
            .map_err(|_| io::Error::other("native model projection pair is an error"))
    };
    let mut model_correlation = 400;
    for dialog in generated::MODEL_ARTIFACT_DIALOGS {
        for mode in 0..4 {
            let settings = generated::GuiSettingsState::from_application_value(model_reference(
                model_correlation,
            )?)
            .map_err(io::Error::other)?;
            let expected_projection = generated::ModelSettingsProjection::from_application_value(
                model_reference(model_correlation + 1)?,
            )
            .map_err(io::Error::other)?;
            model_correlation += 2;
            let actual = generated::project_model_settings(&settings, dialog.target.workflow)
                .ok_or_else(|| io::Error::other("generated model draft projection is missing"))?;
            require(
                actual == expected_projection,
                "native and Rust model projections differ",
            )?;
            require(
                actual.key.classlayoutpath == "/tmp/fixture-model.classes.json",
                "descriptor disappeared from a workflow projection",
            )?;
            require(
                actual.key.input
                    == if mode == 2 {
                        generated::ModelArtifactInputKind::None
                    } else {
                        dialog.target.input
                    },
                "draft input meaning changed",
            )?;
        }
    }
    let expected = mmltk_browser_app::generated::AnnotationSnapshot::from_application_value(
        reference
            .result
            .clone()
            .map_err(|_| io::Error::other("native reference is an error"))?,
    )
    .map_err(io::Error::other)?;
    require(
        annotation == Some(&expected),
        "positional Annotation transport changed a logical, displayed or inactive field",
    )?;
    let transported = expected.clone().into_application_transport_value();
    if let mmltk_browser_app::application_codec::Value::Array(fields) = &transported {
        for count in [fields.len() - 1, fields.len() + 1] {
            let mut invalid = fields.clone();
            invalid.resize(count, mmltk_browser_app::application_codec::Value::Null);
            require(
                mmltk_browser_app::generated::AnnotationSnapshot::from_application_transport_value(
                    mmltk_browser_app::application_codec::Value::Array(invalid),
                )
                .is_err(),
                "positional Annotation decoder accepted an incorrect field count",
            )?;
        }
    } else {
        return Err(io::Error::other("generated Annotation output is not positional").into());
    }
    require(
        mmltk_browser_app::generated::AnnotationSnapshot::from_application_transport_value(
            transported,
        )
        .map_err(io::Error::other)?
            == expected,
        "generated positional Annotation codec does not round trip",
    )?;
    require(
        mmltk_browser_app::generated::AnnotationSnapshot::from_application_transport_value(
            expected.into_application_value(),
        )
        .is_err(),
        "positional output decoder accepted named persistence data",
    )?;
    use mmltk_browser_app::generated;
    let training = generated::TrainingRecord::from_application_value(model_reference(700)?)
        .map_err(io::Error::other)?;
    let training_transport =
        generated::TrainingRecord::from_application_transport_value(model_reference(701)?)
            .map_err(io::Error::other)?;
    let ema_source = generated::TrainingMetricSource {
        scope: generated::TrainingRecordScope::Model,
        modelid: 23,
        weights: generated::EvaluatedWeights::Ema,
    };
    require(
        training == training_transport
            && training.metric_source() == ema_source
            && training_transport.metric_source() == ema_source
            && training.progress.evaluationpurpose.is_none()
            && training.progress.scalars.total == Some(1.25)
            && training.progress.scalars.classification.is_none()
            && training
                .progress
                .val
                .as_ref()
                .is_some_and(|value| value.bbox.ap == 0.625)
            && training.droppedbefore == 2
            && training.sequence == 17,
        "training metric values, unavailability or selected weight provenance changed",
    )?;
    let scalar = |field| training.progress.scalars.value(field);
    require(
        scalar(generated::TrainingScalarsField::LearningRate) == Some(0.0001)
            && scalar(generated::TrainingScalarsField::LearningRateMin) == Some(0.00001)
            && scalar(generated::TrainingScalarsField::LearningRateMax) == Some(0.001)
            && scalar(generated::TrainingScalarsField::CorrespondenceWeighted) == Some(0.25)
            && scalar(generated::TrainingScalarsField::Classification).is_none()
            && training.progress.fullcheckpointpath == "/copied/full.pt"
            && training.progress.checkpointpath == "/run/epoch.pth",
        "reflected scalar projection or distinct resumable artifact paths changed",
    )?;
    {
        use generated::ConfidenceMetricsField::{F1, Precision, Recall};
        use generated::MetricSummaryField::*;
        let evaluation = training.progress.val.as_ref().unwrap();
        let fields = [
            Ap,
            Ap50,
            Ap75,
            AverageRecall(0),
            AverageRecall(1),
            AverageRecall(2),
            AreaAp(0),
            AreaAp(1),
            AreaAp(2),
            AreaAr(0),
            AreaAr(1),
            AreaAr(2),
            Confidence(Precision),
            Confidence(Recall),
            Confidence(F1),
            ConfidenceThreshold,
        ];
        for (summary, expected) in [
            (
                &evaluation.bbox,
                [
                    Some(0.625),
                    Some(0.875),
                    Some(0.375),
                    Some(0.125),
                    None,
                    Some(0.75),
                    None,
                    Some(0.25),
                    Some(0.5),
                    Some(0.3125),
                    Some(0.5625),
                    None,
                    Some(0.8125),
                    Some(0.4375),
                    Some(0.6875),
                    Some(0.1875),
                ],
            ),
            (
                evaluation.mask.as_ref().unwrap(),
                [
                    Some(0.0625),
                    Some(0.9375),
                    Some(0.15625),
                    Some(0.21875),
                    Some(0.28125),
                    None,
                    Some(0.34375),
                    None,
                    Some(0.40625),
                    None,
                    Some(0.46875),
                    Some(0.53125),
                    Some(0.59375),
                    Some(0.65625),
                    Some(0.71875),
                    Some(0.78125),
                ],
            ),
        ] {
            require(
                summary.available && fields.map(|field| summary.value(field)) == expected,
                "reflected evaluation leaves changed across native/Rust transport",
            )?;
            require(
                summary.value(AverageRecall(usize::MAX)).is_none()
                    && summary.value(AreaAp(usize::MAX)).is_none()
                    && summary.value(AreaAr(usize::MAX)).is_none(),
                "invalid scalar selector was accepted",
            )?;
        }
        require(
            evaluation.bbox.detectionlimits == [2, 20, 200]
                && evaluation.mask.as_ref().unwrap().detectionlimits == [3, 30, 300],
            "detection caps changed",
        )?;
    }
    let training_page =
        generated::TrainingHistoryPage::from_application_value(model_reference(702)?)
            .map_err(io::Error::other)?;
    let transported_training_page =
        generated::TrainingHistoryPage::from_application_transport_value(model_reference(703)?)
            .map_err(io::Error::other)?;
    require(
        training_page == transported_training_page
            && training_page.generation == 9
            && training_page.nextcursor == 123
            && training_page.records == [training],
        "bounded training history did not survive both codecs",
    )?;
    let pass = generated::TrainingRecord::from_application_value(model_reference(704)?)
        .map_err(io::Error::other)?;
    let pass_transport =
        generated::TrainingRecord::from_application_transport_value(model_reference(705)?)
            .map_err(io::Error::other)?;
    let selection_source = generated::TrainingMetricSource {
        scope: generated::TrainingRecordScope::Session,
        modelid: 0,
        weights: generated::EvaluatedWeights::Soup,
    };
    require(
        pass == pass_transport
            && pass.metric_source() == selection_source
            && pass_transport.metric_source() == selection_source
            && pass.progress.evaluationpurpose
                == Some(generated::EvaluationPurpose::SelectionValidation)
            && (pass.progress.completedimages, pass.progress.totalimages) == (3, 7),
        "active evaluation pass identity or counts changed across native/Rust transport",
    )?;
    let history = generated::encode_training_History(
        1,
        generated::TrainingHistoryQuery {
            generation: 9,
            cursor: 123,
            count: generated::default_request_trainingHistorycount().map_err(io::Error::other)?,
        },
    );
    require(
        history.record.endpoint_id == 6009522715651029925,
        "training history endpoint identity changed",
    )?;
    let metric_page =
        generated::EvaluationDetailPage::from_application_value(model_reference(600)?)
            .map_err(io::Error::other)?;
    let transported_page =
        generated::EvaluationDetailPage::from_application_transport_value(model_reference(601)?)
            .map_err(io::Error::other)?;
    require(
        metric_page == transported_page
            && metric_page.rows.len() == 2
            && metric_page.rows[0].precisioncurve[9][100] == 0.125,
        "native validation detail grid did not survive both codecs",
    )?;
    require(
        metric_page.rows[0].category.is_none()
            && metric_page.rows[0].categoryname.is_none()
            && metric_page.rows[1].category == Some(5)
            && metric_page.rows[1]
                .categoryname
                .as_ref()
                .is_some_and(|name| name.value == "é".repeat(128)),
        "bounded evaluated names or aggregate identity were lost",
    )?;
    let axes = &generated::EVALUATION_AXIS_CATALOG[0];
    require(
        axes.iou
            == <[f64; 10]>::from_application_value(model_reference(604)?)
                .map_err(io::Error::other)?
            && axes.iou
                == <[f64; 10]>::from_application_transport_value(model_reference(605)?)
                    .map_err(io::Error::other)?
            && axes.recall
                == <[f64; 101]>::from_application_value(model_reference(606)?)
                    .map_err(io::Error::other)?
            && axes.recall
                == <[f64; 101]>::from_application_transport_value(model_reference(607)?)
                    .map_err(io::Error::other)?
            && axes.confidence
                == <[f64; 101]>::from_application_value(model_reference(608)?)
                    .map_err(io::Error::other)?
            && axes.confidence
                == <[f64; 101]>::from_application_transport_value(model_reference(609)?)
                    .map_err(io::Error::other)?
            && axes.iou.len() == metric_page.rows[0].precisioncurve.len()
            && axes.recall.len() == metric_page.rows[0].precisioncurve[0].len(),
        "static metric axes differ from native values or actual curve extents",
    )?;
    for correlation in [610, 612] {
        require(
            generated::EvaluationDetailPage::from_application_value(model_reference(correlation)?)
                .is_err()
                && generated::EvaluationDetailPage::from_application_transport_value(
                    model_reference(correlation + 1)?,
                )
                .is_err(),
            "metric page codec accepted oversized rows or category names",
        )?;
    }
    let query = generated::encode_validation_Details(
        1,
        generated::EvaluationDetailQuery {
            generation: 7,
            offset: 0,
            count: 4,
        },
    );
    require(
        query.record.endpoint_id == 8227943998713357562
            && query
                .record
                .fields
                .iter()
                .map(|field| field.field_id)
                .collect::<Vec<_>>()
                == [
                    14315253701558637748,
                    17534743922720314413,
                    12467602364773788561,
                ],
        "validation detail endpoint or stable request field identities changed",
    )?;
    require(
        generated::REFLECTED_FIELD_FACTS.iter().any(|field| {
            field.owner == "EvaluationMetricDetail"
                && field.name == "precision_curve"
                && field.catalog_provider == Some("EvaluationAxisCatalog")
        }),
        "curve declaration lost its canonical axis provider",
    )?;
    let sample_image =
        generated::ValidationImageMetadata::from_application_value(model_reference(602)?)
            .map_err(io::Error::other)?;
    let transported_image =
        generated::ValidationImageMetadata::from_application_transport_value(model_reference(603)?)
            .map_err(io::Error::other)?;
    require(
        sample_image == transported_image
            && sample_image.samples[0].identity.datasetindex == 3
            && sample_image.samples[0].identity.generation == 7
            && sample_image.samples[0].labels[0].rgb.0 == [17, 93, 201]
            && sample_image.frame.cleanrevision == 70
            && sample_image.frame.content
                == generated::VisualRegion {
                    x: 0,
                    y: 0,
                    width: 768,
                    height: 512,
                }
            && sample_image.frame.extent
                == generated::VisualExtent {
                    width: 768,
                    height: 512,
                }
            && sample_image.samples[0].crop
                == generated::VisualRegion {
                    x: 0,
                    y: 0,
                    width: 256,
                    height: 256,
                }
            && sample_image.samples[0].pixelextent
                == generated::VisualExtent {
                    width: 640,
                    height: 640,
                }
            && sample_image.samples[0].sourceextent
                == generated::VisualExtent {
                    width: 1280,
                    height: 640,
                }
            && sample_image.samples[0].content
                == generated::VisualRegion {
                    x: 0,
                    y: 160,
                    width: 640,
                    height: 320,
                }
            && sample_image.overlays.predictionlayer
            && sample_image.overlays.groundtruthlayer
            && sample_image.samples[0].labels[0].groundtruth
            && !sample_image.overlays.predictionboxes
            && sample_image.overlays.predictionmasks
            && !sample_image.overlays.groundtruthboxes
            && sample_image.overlays.groundtruthmasks,
        "native validation sample image metadata did not survive both codecs",
    )?;
    let paired_product = generated::decode_workspace_image_product(
        generated::application_system_stable_id(generated::ApplicationSystem::Validation),
        model_reference(603)?,
    )
    .map_err(io::Error::other)?;
    let copied_product = paired_product.clone();
    require(
        matches!((&paired_product, &copied_product),
        (generated::WorkspaceImageProduct::Validation(first), generated::WorkspaceImageProduct::Validation(next))
            if std::sync::Arc::ptr_eq(first, next) && first.as_ref() == &sample_image),
        "image product cloning copied or changed the immutable native metadata",
    )?;
    let validation =
        validation.ok_or_else(|| io::Error::other("validation bootstrap is missing"))?;
    require(
        validation.metrics.as_ref().is_some_and(|summary| {
            summary.bbox.areaap == [Some(0.0), None, Some(1.0)] && summary.mask.is_none()
        }) && validation.sampleavailable[0]
            && validation.sampleidentities[0].generation == 7,
        "validation summary availability or sample identity was lost",
    )?;
    for (kind, session) in [
        (generated::PresentationSourceKind::None, 0),
        (generated::PresentationSourceKind::Explore, 1),
        (generated::PresentationSourceKind::Annotation, 2),
        (generated::PresentationSourceKind::Predict, 3),
        (generated::PresentationSourceKind::Live, 4),
        (generated::PresentationSourceKind::Upscale, 5),
        (generated::PresentationSourceKind::Validation, 6),
    ] {
        require(
            generated::presentation_source_session(kind) == session,
            "stable browser session changed",
        )?;
        let Some(source) = generated::registered_presentation_source(kind) else {
            require(session == 0, "registered visual source missing")?;
            continue;
        };
        let Some(ServerRecord::IntentReply(reply)) = records.iter().find(|r| matches!(r, ServerRecord::IntentReply(reply) if reply.correlation == 1700 + session)) else {
            return Err(io::Error::other("native graphics frame fixture missing").into());
        };
        let frame = generated::VisualFrame::from_application_transport_value(
            reply
                .result
                .clone()
                .map_err(|_| io::Error::other("native graphics frame unavailable"))?,
        )
        .map_err(io::Error::other)?;
        require(
            frame.source == source && frame.revision == 7 + session,
            "native graphics identity differs from source registration",
        )?;
        let clean = generated::visual_clean_content_identity(&frame);
        require(
            clean.revision == 43 && clean.content.x == 1 && clean.extent.width == 32,
            "native clean-content identity differs from Rust projection",
        )?;
        let mut semantic = frame.clone();
        semantic.revision += 1;
        require(
            generated::visual_clean_content_identity(&semantic) == clean,
            "semantic-only change replaced clean identity",
        )?;
        semantic.cleanrevision = 0;
        require(
            generated::visual_clean_content_identity(&semantic).revision == semantic.revision,
            "zero clean revision fallback changed",
        )?;
        semantic = frame.clone();
        semantic.extent.width += 1;
        require(
            generated::visual_clean_content_identity(&semantic) != clean,
            "geometry change retained clean identity",
        )?;
    }
    for (correlation, selected) in [(17, false), (18, true)] {
        let Some(ServerRecord::IntentReply(reply)) = records.iter().find(|record| {
            matches!(
                record,
                ServerRecord::IntentReply(reply)
                    if reply.correlation == correlation
            )
        }) else {
            return Err(io::Error::other("native IntentReply fixture is missing").into());
        };
        let typed_reply = mmltk_browser_app::generated::decode_application_reply(
            mmltk_browser_app::generated::ENDPOINT_FileDialog_Open,
            reply.result.clone().map_err(|_| {
                io::Error::other("native fixture unexpectedly contains an error reply")
            })?,
        )
        .map_err(|error| {
            io::Error::other(format!(
                "native reply {correlation} typed decode failed: {error}"
            ))
        })?;
        let ApplicationReply::FileDialogOpen(snapshot) = typed_reply else {
            return Err(io::Error::other(
                "native reply did not decode into the generated reply union",
            )
            .into());
        };
        let selection = snapshot
            .selection
            .ok_or_else(|| io::Error::other("native dialog reply omitted its result"))?;
        require(
            mmltk_browser_app::generated::FILE_DIALOGS
                .iter()
                .any(|dialog| {
                    matches!(
                        &selection.target,
                        mmltk_browser_app::generated::FileDialogTarget::SettingsFieldTarget(target)
                            if dialog.stable_field_id == target.stableid
                    )
                }),
            "native dialog reply does not reference a generated dialog",
        )?;
        match selection.result {
            mmltk_browser_app::generated::
                FileDialogCancelledOrFileDialogSelectedVariant::FileDialogSelected(value) => {
                    require(selected, "native dialog selected/cancelled fixture changed")?;
                    require(
                        value.path == "/tmp/protocol-v17-fixture",
                        "native dialog selected path changed",
                    )?;
                }
            mmltk_browser_app::generated::
                FileDialogCancelledOrFileDialogSelectedVariant::FileDialogCancelled(_) => {
                    require(!selected, "native dialog selected/cancelled fixture changed")?;
                }
        }
    }
    let Some(ServerRecord::SystemEvent(event)) = records
        .iter()
        .find(|record| matches!(record, ServerRecord::SystemEvent(_)))
    else {
        return Err(io::Error::other("native SystemEvent fixture is missing").into());
    };
    require(
        matches!(&event.event, ApplicationEvent::SettingsSettingsChanged(_)),
        "native event did not decode into the generated event union",
    )?;
    Ok(())
}

fn annotation_edit_fixtures() -> Result<
    Vec<(&'static str, mmltk_browser_app::generated::AnnotationEdit)>,
    Box<dyn std::error::Error>,
> {
    use generated::{AnnotationColorChannel, AnnotationColorRangeMember};
    use mmltk_browser_app::generated;
    let range = |values: [[f32; 3]; 3], sampling| -> io::Result<_> {
        let color = generated::AnnotationColor {
            hue: 0.0,
            saturation: 0.0,
            value: 0.0,
        };
        let mut range = generated::AnnotationColorRange {
            center: color.clone(),
            minus: color.clone(),
            plus: color,
            sampling,
        };
        for &member in AnnotationColorRangeMember::ALL {
            for &channel in AnnotationColorChannel::ALL {
                let value = values[member as usize][channel as usize];
                *channel.get_mut(member.get_mut(&mut range)) = value;
                require(
                    *channel.get(member.get(&range)) == value,
                    "mask color selectors must read the edited channel",
                )?;
            }
        }
        Ok(range)
    };
    Ok(vec![
        (
            "Intent:annotation.Edit.0",
            generated::AnnotationEdit::AnnotationToolEdit(generated::AnnotationToolEdit {
                tool: generated::AnnotationTool::Select,
            }),
        ),
        (
            "Intent:annotation.Edit.1",
            generated::AnnotationEdit::AnnotationSetupEdit(generated::AnnotationSetupEdit {
                action: generated::AnnotationSetupAction::ReloadFrame,
            }),
        ),
        (
            "Intent:annotation.Edit.2",
            generated::AnnotationEdit::AnnotationHoldEdit(generated::AnnotationHoldEdit {
                enabled: true,
            }),
        ),
        (
            "Intent:annotation.Edit.3",
            generated::AnnotationEdit::AnnotationSidebarEdit(generated::AnnotationSidebarEdit {
                command: generated::AnnotationSidebarCommand::Assist,
            }),
        ),
        (
            "Intent:annotation.Edit.4",
            generated::AnnotationEdit::AnnotationObjectEdit(generated::AnnotationObjectEdit {
                object: 0,
            }),
        ),
        (
            "Intent:annotation.Edit.5",
            generated::AnnotationEdit::AnnotationCategoryEdit(generated::AnnotationCategoryEdit {
                category: generated::AnnotationText::try_from("fixture")?,
            }),
        ),
        (
            "Intent:annotation.Edit.6",
            generated::AnnotationEdit::AnnotationSelectedObjectEdit(
                generated::AnnotationSelectedObjectEdit {
                    category: 0,
                    enabled: true,
                },
            ),
        ),
        (
            "Intent:annotation.Edit.7",
            generated::AnnotationEdit::AnnotationSplineEdit(generated::AnnotationSplineEdit {
                segment: 0,
            }),
        ),
        (
            "Intent:annotation.Edit.8",
            generated::AnnotationEdit::AnnotationSplineHandleEdit(
                generated::AnnotationSplineHandleEdit {
                    handle: generated::AnnotationHandleRole::SplineInHandle,
                    mode: generated::AnnotationSplineHandleMode::Corner,
                    point: generated::AnnotationPoint { x: 1.0, y: 2.0 },
                },
            ),
        ),
        (
            "Intent:annotation.Edit.9",
            generated::AnnotationEdit::AnnotationSkeletonEdit(generated::AnnotationSkeletonEdit {
                joint: 0,
            }),
        ),
        (
            "Intent:annotation.Edit.10",
            generated::AnnotationEdit::AnnotationSkeletonConnectionEdit(
                generated::AnnotationSkeletonConnectionEdit {
                    first: 0,
                    second: 1,
                    connected: true,
                },
            ),
        ),
        (
            "Intent:annotation.Edit.11",
            generated::AnnotationEdit::AnnotationMaskCleanupEdit(
                generated::AnnotationMaskCleanupEdit {
                    operation: generated::AnnotationMaskCleanup::LargestComponent,
                    radius: generated::default_uimaskcleanupradius().unwrap() as u16,
                },
            ),
        ),
        (
            "Intent:annotation.Edit.12",
            generated::AnnotationEdit::AnnotationMaskColorsEdit(
                generated::AnnotationMaskColorsEdit {
                    sup: range(
                        [[10.0, 0.11, 0.12], [20.0, 0.21, 0.22], [30.0, 0.31, 0.32]],
                        true,
                    )?,
                    nosup: range(
                        [[40.0, 0.41, 0.42], [50.0, 0.51, 0.52], [60.0, 0.61, 0.62]],
                        false,
                    )?,
                },
            ),
        ),
        (
            "Intent:annotation.Edit.13",
            generated::AnnotationEdit::AnnotationSceneEdit(generated::AnnotationSceneEdit {}),
        ),
        (
            "Intent:annotation.Edit.14",
            generated::AnnotationEdit::AnnotationUndoEdit(generated::AnnotationUndoEdit {}),
        ),
        (
            "Intent:annotation.Edit.15",
            generated::AnnotationEdit::AnnotationRedoEdit(generated::AnnotationRedoEdit {}),
        ),
        (
            "Intent:annotation.Edit.16",
            generated::AnnotationEdit::AnnotationClassEdit(generated::AnnotationClassEdit {
                category: 0,
            }),
        ),
        (
            "Intent:annotation.Edit.17",
            generated::AnnotationEdit::AnnotationMoveObjectEdit(
                generated::AnnotationMoveObjectEdit {
                    object: 1,
                    destination: 0,
                },
            ),
        ),
    ])
}

fn validate_live_controls() -> io::Result<()> {
    use mmltk_browser_app::generated::*;

    let constraints = [
        (
            "LiveClassOverride",
            "threshold",
            constraint_liveclassoverridethreshold(),
        ),
        (
            "LiveAssistLayer",
            "strength",
            constraint_liveassistlayerstrength(),
        ),
        (
            "LiveDetectionPolicy",
            "gain",
            constraint_livedetectionpolicygain(),
        ),
        (
            "AssistEdgeSelection",
            "smoothing",
            constraint_assistedgeselectionsmoothing(),
        ),
        (
            "AssistEdgeSelection",
            "low",
            constraint_assistedgeselectionlow(),
        ),
        (
            "AssistEdgeSelection",
            "high",
            constraint_assistedgeselectionhigh(),
        ),
        (
            "ImageAssistRecipe",
            "radius",
            constraint_imageassistreciperadius(),
        ),
        (
            "LiveDetectionPolicy",
            "classes",
            constraint_livedetectionpolicyclasses(),
        ),
        (
            "LiveDetectionPolicy",
            "regions",
            constraint_livedetectionpolicyregions(),
        ),
        (
            "LiveDetectionPolicy",
            "layers",
            constraint_livedetectionpolicylayers(),
        ),
        (
            "ImageAssistRecipe",
            "seeds",
            constraint_imageassistrecipeseeds(),
        ),
    ];
    let mut identities = BTreeSet::new();
    for (owner, member, constraint) in constraints {
        require(
            constraint.stable_field_id != 0
                && identities.insert(constraint.stable_field_id)
                && (constraint.maximum_items > 0
                    || constraint.minimum.zip(constraint.maximum).is_some())
                && REFLECTED_FIELD_FACTS.iter().any(|fact| {
                    fact.owner == owner
                        && fact.name == member
                        && fact.finite == constraint.finite
                        && fact.minimum == constraint.minimum
                        && fact.maximum == constraint.maximum
                        && fact.max_items == constraint.maximum_items
                }),
            "Live authoring constraints differ from the reflected declaration",
        )?;
    }
    for &channel in AnnotationColorChannel::ALL {
        let (member, maximum) = match channel {
            AnnotationColorChannel::Hue => ("hue", 360.0),
            AnnotationColorChannel::Saturation => ("saturation", 1.0),
            AnnotationColorChannel::Value => ("value", 1.0),
        };
        let constraint = channel.constraint();
        require(
            constraint.stable_field_id != 0
                && identities.insert(constraint.stable_field_id)
                && constraint.finite
                && constraint.minimum == Some(0.0)
                && constraint.maximum == Some(maximum)
                && REFLECTED_FIELD_FACTS.iter().any(|fact| {
                    fact.owner == "AnnotationColor"
                        && fact.name == member
                        && !fact.finite
                        && fact.minimum.is_none()
                        && fact.maximum.is_none()
                }),
            "HSV authoring bounds or wire admission changed",
        )?;
    }
    let mut selection = default_imageassistrecipe().map_err(io::Error::other)?.color;
    for (index, &member) in AssistColorMember::ALL.iter().enumerate() {
        let color = member.get_mut(&mut selection);
        let marker = (index + 1) as f32;
        *AnnotationColorChannel::Hue.get_mut(color) = marker;
        *AnnotationColorChannel::Saturation.get_mut(color) = marker / 8.0;
        *AnnotationColorChannel::Value.get_mut(color) = marker / 16.0;
    }
    for (index, &member) in AssistColorMember::ALL.iter().enumerate() {
        let expected = match member {
            AssistColorMember::Swatch => &selection.swatch,
            AssistColorMember::CoreMinus => &selection.coreminus,
            AssistColorMember::CorePlus => &selection.coreplus,
            AssistColorMember::OuterMinus => &selection.outerminus,
            AssistColorMember::OuterPlus => &selection.outerplus,
        };
        let marker = (index + 1) as f32;
        let actual = member.get(&selection);
        require(
            actual == expected
                && (expected.hue, expected.saturation, expected.value)
                    == (marker, marker / 8.0, marker / 16.0)
                && AnnotationColorChannel::ALL
                    .iter()
                    .map(|channel| *channel.get(actual))
                    .eq([expected.hue, expected.saturation, expected.value]),
            "color authoring selectors changed their native fields",
        )?;
    }
    for &algorithm in ASSIST_EDGE_ALGORITHM_VALUES {
        let expected: &[u8] = match algorithm {
            AssistEdgeAlgorithm::Sobel => &[3, 5],
            AssistEdgeAlgorithm::Bypass
            | AssistEdgeAlgorithm::Canny
            | AssistEdgeAlgorithm::Scharr => &[3],
        };
        require(
            assist_edge_kernels(algorithm) == expected,
            "invalid edge kernel choices",
        )?;
    }
    let class = default_liveclassoverride().map_err(io::Error::other)?;
    let region = default_livepolicyregion().map_err(io::Error::other)?;
    let layer = default_liveassistlayer().map_err(io::Error::other)?;
    require(
        class.threshold == default_workflowslivedisplayconfidence().map_err(io::Error::other)?
            && region.enabled
            && region.target.is_none()
            && layer.recipe == default_imageassistrecipe().map_err(io::Error::other)?,
        "inconsistent native authoring defaults",
    )
}

fn live_layer_fixture(hue: f32) -> Result<Vec<u8>, Box<dyn std::error::Error>> {
    use LiveClassEditOrLiveRegionEditOrLiveLayerEditOrLiveSeedEditOrLiveGainEditOrLivePolicyResetOrLiveCropRuleEditVariant as Mutation;
    use mmltk_browser_app::generated::*;

    let mut layer = default_liveassistlayer()?;
    layer.id.value = 17;
    layer.target = Some(LiveClassKey {
        catalog: 8,
        name: ClassName {
            value: "red".into(),
        },
    });
    let capture = LiveFrameGeometry {
        cropregions: Vec::new(),
        preview: false,
        source: LiveSource::Screen,
        identity: LiveGeometryIdentity {
            session: 9,
            generation: 3,
        },
        sourceextent: VisualExtent {
            width: 400,
            height: 300,
        },
        sampled: VisualRegion {
            x: 25,
            y: 60,
            width: 120,
            height: 90,
        },
    };
    layer.binding = Some(capture.spatial_binding());
    let mut recipe = default_imageassistrecipe()?;
    recipe.color.enabled = true;
    recipe.color.swatch.hue = hue;
    recipe.edge.algorithm = AssistEdgeAlgorithm::Sobel;
    recipe.edge.kernel = 5;
    recipe.connected = true;
    recipe.seeds = vec![
        AssistSeed {
            operation: AssistSeedOperation::Add,
            x: 6,
            y: 14,
            shape: AssistSeedShape::Connected,
        },
        AssistSeed {
            operation: AssistSeedOperation::Subtract,
            x: 11,
            y: 18,
            shape: AssistSeedShape::Connected,
        },
    ];
    layer.recipe = recipe;
    Ok(encode_live_EditPolicy(
        29,
        LivePolicyEdit {
            version: 7,
            delivery: LiveEditDelivery::Commit,
            mutation: Mutation::LiveLayerEdit(LiveLayerEdit {
                operation: LiveListOperation::Insert,
                index: 0,
                destination: 0,
                value: Some(layer),
            }),
        },
    )
    .record
    .encode()?)
}

fn application_record_fixtures() -> Result<Vec<(&'static str, Vec<u8>)>, Box<dyn std::error::Error>>
{
    use mmltk_browser_app::generated;

    let dialog = generated::FILE_DIALOGS
        .first()
        .ok_or_else(|| io::Error::other("fixture requires a reflected file dialog"))?;
    let model_dialog = generated::MODEL_ARTIFACT_DIALOGS
        .first()
        .ok_or_else(|| io::Error::other("fixture requires a reflected model artifact dialog"))?;
    let settings_update =
        generated::update_currentview(generated::default_currentview().map_err(io::Error::other)?);
    let mouse = generated::WorkspaceMouse {
        source: generated::PresentationSourceKind::Annotation,
        peerepoch: 1,
        documentepoch: 1,
        kind: generated::WorkspaceMouseKind::Motion,
        point: Some(generated::WorkspacePoint { x: 1.25, y: 2.5 }),
        wheelunit: generated::WorkspaceWheelUnit::Pixels,
        wheel: generated::WorkspacePoint { x: 0.125, y: -0.25 },
        ..generated::default_workspace_mouse()
    };
    let batch_encoded = generated::encode_workspace_mouse(mouse)?.encode()?;
    Ok(vec![
        ("Intent:live.EditPolicy", live_layer_fixture(359.0)?),
        (
            "Intent:live.EditPolicy.invalid-hue",
            live_layer_fixture(361.0)?,
        ),
        (
            "Intent:settings.Update",
            generated::encode_settings_Update(
                19,
                generated::SettingsUpdateRequest {
                    trainingmodelcount: None,
                    liveslot: None,
                    livemembershipversion: 0,
                    laneconfiguration: None,
                    updates: vec![settings_update],
                },
            )
            .record
            .encode()?,
        ),
        (
            "Intent:file_dialog.Open",
            generated::encode_filedialog_Open(
                17,
                generated::FileDialogOpen {
                    target: generated::FileDialogTarget::SettingsFieldTarget(
                        generated::SettingsFieldTarget {
                            stableid: dialog.stable_field_id,
                        },
                    ),
                },
            )
            .record
            .encode()?,
        ),
        (
            "Intent:file_dialog.Browse",
            generated::encode_filedialog_Browse(
                24,
                generated::FileDialogBrowse {
                    generation: 1,
                    revision: 2,
                    action: generated::FileDialogAction::Navigate,
                    path: "folder/資料".into(),
                },
            )
            .record
            .encode()?,
        ),
        (
            "Intent:file_dialog.Open.model_artifact",
            generated::encode_filedialog_Open(
                23,
                generated::FileDialogOpen {
                    target: generated::FileDialogTarget::ModelArtifactTarget(
                        model_dialog.target.clone(),
                    ),
                },
            )
            .record
            .encode()?,
        ),
        (
            "Interaction:explore.UpdateViewport",
            generated::encode_explore_UpdateViewport(generated::ExploreViewportUpdate {
                viewport: generated::ExploreViewport {
                    extent: generated::VisualExtent {
                        width: 64,
                        height: 64,
                    },
                    firstrow: 0,
                    rowcount: 1,
                    columns: 1,
                },
            })?
            .encode()?,
        ),
        ("Interaction:annotation.Input", batch_encoded),
    ])
}

fn main() -> Result<(), Box<dyn std::error::Error>> {
    use mmltk_browser_app::generated;

    let destination = std::env::args_os()
        .nth(1)
        .map(PathBuf::from)
        .ok_or("fixture destination is required")?;
    validate_generated_surfaces()?;
    validate_server_fixture()?;
    let mut output = String::new();
    let mut records = application_record_fixtures()?;
    for (index, (name, edit)) in annotation_edit_fixtures()?.into_iter().enumerate() {
        if let generated::AnnotationEdit::AnnotationMaskColorsEdit(colors) = &edit {
            let mut colors = colors.clone();
            colors.sup.center.hue = 361.0;
            records.push((
                "Intent:annotation.Edit.invalid-hue",
                generated::encode_annotation_Edit(
                    149,
                    generated::AnnotationEditRequest {
                        edit: generated::AnnotationEdit::AnnotationMaskColorsEdit(colors),
                    },
                )
                .record
                .encode()?,
            ));
        }
        records.push((
            name,
            mmltk_browser_app::generated::encode_annotation_Edit(
                100 + index as u64,
                mmltk_browser_app::generated::AnnotationEditRequest { edit },
            )
            .record
            .encode()?,
        ));
    }
    records.push((
        "IntegrationControl",
        generated::IntegrationControl {
            protocolversion: generated::BROWSER_PROTOCOL_VERSION,
            receipt: generated::IntegrationControlReceipt {
                kind: generated::IntegrationControlKind::Settled,
                sequence: 1,
                progress: 0,
                failureline: 0,
                failure: String::new(),
                readgeneration: 0,
                compiledindex: 0,
            },
        }
        .encode()?,
    ));
    for (name, kind, generation, index) in [
        (
            "IntegrationControl:capacity",
            generated::IntegrationControlKind::CapacityArmRequested,
            0,
            0,
        ),
        (
            "IntegrationControl:visible-arm",
            generated::IntegrationControlKind::VisibleReadArmRequested,
            0,
            0,
        ),
        (
            "IntegrationControl:visible-release",
            generated::IntegrationControlKind::VisibleReadReleaseRequested,
            7,
            0,
        ),
    ] {
        records.push((
            name,
            generated::IntegrationControl {
                protocolversion: generated::BROWSER_PROTOCOL_VERSION,
                receipt: generated::IntegrationControlReceipt {
                    kind,
                    sequence: 1,
                    progress: 0,
                    failureline: 0,
                    failure: String::new(),
                    readgeneration: generation,
                    compiledindex: index,
                },
            }
            .encode()?,
        ));
    }
    for (kind, record) in records {
        write!(&mut output, "{kind} ")?;
        for byte in record {
            write!(&mut output, "{byte:02x}")?;
        }
        output.push('\n');
    }
    let temporary = destination.with_extension(format!("tmp.{}", std::process::id()));
    fs::write(&temporary, output)?;
    fs::rename(temporary, destination)?;
    Ok(())
}
