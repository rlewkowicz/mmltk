include(MmltkComponent)

mmltk_add_header_component(mmltk::controller::application_boundary
    HEADERS
        application_boundary.h
        integration_control.h
        integration_scenarios.h
        visual_source.h
    LINK mmltk::frameworks::reflection)

mmltk_add_static_component(mmltk::controller::contracts)
mmltk_link_declarations(mmltk_controller_contracts PUBLIC
    mmltk::backend::imaging::resample
    mmltk::backend::ml::runtime
    mmltk::frameworks::gpu
    mmltk::frameworks::serialization)

mmltk_register_headers(mmltk_controller_contracts PUBLIC
        workspace/annotation_limits.h
        workspace/annotation.h
        artifact.h
        compute.h
        diagnostic_context.h
        workflow/explore_filter.h
        settings/gui_settings.h
        settings/gui_settings_mutation.h
        settings/gui_settings_states.h
        workflow/live_slot_target.h
        model/model.h
        model/model_selection.h
        model/model_selection_types.h
        provider.h
        provider_family.h
        settings/settings.h
        settings/settings_commands.h
        settings/settings_projection.h
        settings/settings_vocabulary.h
        workflow/source_selection.h
        workflow/prediction_output.h
        workflow/validation_display.h
        workflow/workflow_output.h
        workflow/view_state.h
        workflow/workflow_path_dialogs.h
        workflow/workflows.h
        workspace/workspace.h
        workspace/workspace_input.h)

mmltk_register_ordinary_sources(
    mmltk_controller_contracts
    model/model_selection.cpp
    workspace/annotation_serialization.cpp
    settings/gui_settings_mutation.cpp
    settings/gui_settings_states.cpp
    integration_control.cpp
)
mmltk_register_module_consumers(
    mmltk_controller_contracts
    settings/gui_settings.cpp)
target_link_libraries(mmltk_controller_contracts
    PUBLIC mmltk::backend::imaging::primitives
        mmltk::backend::media::declarations
        mmltk::backend::data::catalog
        mmltk::backend::data
        mmltk::controller::application_boundary
        mmltk::backend::models::catalog
        mmltk::backend::models::rfdetr::contract
        mmltk::common::types
        mmltk::common::system
        mmltk::frameworks::reflection
    PRIVATE
        mmltk::common::io
        mmltk::common::logging
        mmltk::frameworks::serialization
        nlohmann_json
)
mmltk_register_header_isolation(mmltk_controller_contracts)
