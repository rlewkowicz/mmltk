include(MmltkComponent)

## Enable the build and installation of the Iced WebAssembly application.
option(BUILD_MMLTK_BROWSER_APP
    "Build and install the iced WebAssembly frontend" ON)
## Path to the installed browser assets relative to the installation prefix.
set(MMLTK_INSTALL_BROWSER_APPDIR
    "${CMAKE_INSTALL_DATADIR}/mmltk/browser-app" CACHE STRING
    "Install-relative directory for packaged browser app assets")
## Required Trunk version used to reproduce the WebAssembly bundle.
set(MMLTK_TRUNK_VERSION "0.21.14" CACHE STRING
    "Required Trunk version for reproducible iced WebAssembly builds")
## Extra Cargo arguments for a focused frontend test run.
set(MMLTK_ICED_TEST_ARGUMENTS "" CACHE STRING
    "Additional Cargo test arguments for focused Iced validation")
## Select JavaScript tests by name and skip Rust test execution while this filter is active.
set(MMLTK_ICED_JS_TEST_PATTERN "" CACHE STRING
    "JavaScript test-name pattern for focused Iced validation")
## Limit validation to one Rust package and skip the JavaScript fixtures.
set(MMLTK_ICED_TEST_PACKAGE "" CACHE STRING
    "Select one existing Rust package and omit JavaScript fixtures")

add_library(mmltk_frontend_iced INTERFACE)
add_library(mmltk::frontend::iced ALIAS mmltk_frontend_iced)
target_link_libraries(mmltk_frontend_iced INTERFACE
    mmltk::controller::browser::protocol_v17
)

## Source root shared by frontend generation and packaging steps.
set(MMLTK_FRONTEND_ICED_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}"
    CACHE INTERNAL "Iced frontend source root")
## Build tree directory holding the verified browser distribution.
set(MMLTK_FRONTEND_ICED_DIST_DIR
    "${CMAKE_BINARY_DIR}/frontend/iced/dist"
    CACHE INTERNAL "Packaged Iced frontend output")

if(BUILD_MMLTK_BROWSER_APP AND BUILD_RFDETR_NATIVE)
    set(_mmltk_iced_source_dir "${CMAKE_SOURCE_DIR}/third_party/iced")
    foreach(_mmltk_required_path IN ITEMS
            "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/Cargo.toml"
            "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/Cargo.lock"
            "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/.cargo/config.toml"
            "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/Trunk.toml"
            "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/index.html"
            "${_mmltk_iced_source_dir}/Cargo.toml"
            )
        if(NOT EXISTS "${_mmltk_required_path}")
            message(FATAL_ERROR "Missing Iced frontend input: ${_mmltk_required_path}")
        endif()
    endforeach()

    find_program(MMLTK_FRONTEND_NODE_EXECUTABLE NAMES node REQUIRED)
    find_program(MMLTK_CARGO_EXECUTABLE NAMES cargo REQUIRED)
    find_program(MMLTK_RUSTC_EXECUTABLE NAMES rustc REQUIRED)
    find_program(MMLTK_RUSTFMT_EXECUTABLE NAMES rustfmt REQUIRED)
    find_program(MMLTK_RUSTUP_EXECUTABLE NAMES rustup REQUIRED)
    find_program(MMLTK_TRUNK_EXECUTABLE NAMES trunk REQUIRED)
    find_program(MMLTK_WASM_BINDGEN_EXECUTABLE NAMES wasm-bindgen REQUIRED)
    find_program(MMLTK_WASM_OPT_EXECUTABLE NAMES wasm-opt REQUIRED)

    execute_process(
        COMMAND "${MMLTK_TRUNK_EXECUTABLE}" --version
        OUTPUT_VARIABLE _mmltk_trunk_version_output
        ERROR_VARIABLE _mmltk_trunk_version_error
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _mmltk_trunk_version_result
    )
    if(NOT _mmltk_trunk_version_result EQUAL 0 OR
       NOT _mmltk_trunk_version_output
           MATCHES "trunk ${MMLTK_TRUNK_VERSION}([^0-9]|$)")
        message(FATAL_ERROR
            "Trunk ${MMLTK_TRUNK_VERSION} is required; got `${_mmltk_trunk_version_output}` "
            "(`${_mmltk_trunk_version_error}`).")
    endif()

    execute_process(
        COMMAND "${MMLTK_RUSTUP_EXECUTABLE}" target list --installed
        OUTPUT_VARIABLE _mmltk_rust_targets
        ERROR_VARIABLE _mmltk_rust_targets_error
        RESULT_VARIABLE _mmltk_rust_targets_result
    )
    if(NOT _mmltk_rust_targets_result EQUAL 0 OR
       NOT "\n${_mmltk_rust_targets}"
           MATCHES "\nwasm32-unknown-unknown(\n|$)")
        message(FATAL_ERROR
            "Rust target wasm32-unknown-unknown is required (`rustup target add wasm32-unknown-unknown`): "
            "${_mmltk_rust_targets_error}")
    endif()

    mmltk_add_excluded_executable(mmltk_frontend_iced_publisher)
    mmltk_register_ordinary_sources(
        mmltk_frontend_iced_publisher browser_dist_publish.cpp)
    set_target_properties(mmltk_frontend_iced_publisher PROPERTIES
        OUTPUT_NAME mmltk-browser-bundle-contract)
    install(TARGETS mmltk_frontend_iced_publisher RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

    set(_phone_dir "${CMAKE_SOURCE_DIR}/src/backend/media/phone")
    set(_studio_manifest "${CMAKE_CURRENT_SOURCE_DIR}/studio-compiler/Cargo.toml")
    set(_workspace_inputs
        "${CMAKE_CURRENT_SOURCE_DIR}/Cargo.toml"
        "${CMAKE_CURRENT_SOURCE_DIR}/Cargo.lock"
        "${CMAKE_CURRENT_SOURCE_DIR}/.cargo/config.toml"
        "${_studio_manifest}"
        "${_phone_dir}/Cargo.toml"
        "${CMAKE_SOURCE_DIR}/third_party/iced_plot/Cargo.toml"
        "${CMAKE_SOURCE_DIR}/third_party/iced_aw/Cargo.toml")
    file(GLOB_RECURSE _app_sources CONFIGURE_DEPENDS LIST_DIRECTORIES false
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*")
    file(GLOB_RECURSE _host_sources CONFIGURE_DEPENDS LIST_DIRECTORIES false
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.rs"
        "${CMAKE_CURRENT_SOURCE_DIR}/examples/*.rs"
        "${CMAKE_CURRENT_SOURCE_DIR}/benches/*.rs"
        "${CMAKE_CURRENT_SOURCE_DIR}/studio-compiler/tests/*"
        "${CMAKE_CURRENT_SOURCE_DIR}/studio-compiler/examples/*.rs"
        "${CMAKE_CURRENT_SOURCE_DIR}/studio-compiler/benches/*.rs"
        "${_phone_dir}/*.rs"
        "${_phone_dir}/src/*.html")
    file(GLOB_RECURSE _mmltk_iced_inputs
        CONFIGURE_DEPENDS
        LIST_DIRECTORIES false
        "${_mmltk_iced_source_dir}/*.rs"
        "${_mmltk_iced_source_dir}/*.ttf"
        "${_mmltk_iced_source_dir}/*.toml"
        "${_mmltk_iced_source_dir}/*.wgsl"
        "${CMAKE_SOURCE_DIR}/third_party/iced_plot/*.rs"
        "${CMAKE_SOURCE_DIR}/third_party/iced_plot/*.toml"
        "${CMAKE_SOURCE_DIR}/third_party/iced_plot/*.wgsl"
        "${CMAKE_SOURCE_DIR}/third_party/iced_aw/*.rs"
        "${CMAKE_SOURCE_DIR}/third_party/iced_aw/*.toml"
        "${CMAKE_SOURCE_DIR}/third_party/iced_aw/*.ttf"
        "${CMAKE_SOURCE_DIR}/third_party/iced-fluent-theme/*.rs"
        "${CMAKE_SOURCE_DIR}/third_party/iced-fluent-theme/*.toml"
        "${CMAKE_SOURCE_DIR}/third_party/iced-fluent-theme/*.ttf"
        "${CMAKE_SOURCE_DIR}/third_party/winit/*.rs"
        "${CMAKE_SOURCE_DIR}/third_party/winit/*.toml"
        "${CMAKE_SOURCE_DIR}/third_party/winit/*.js"
    )
    # Host compiler and fixtures can build with a broken site. Keep their
    # dependency graph separate from the protocol fixture and Wasm package.
    set(_studio_dir "${CMAKE_BINARY_DIR}/generated/frontend/iced")
    set(_studio_entry "${CMAKE_CURRENT_SOURCE_DIR}/site/App.studio.html")
    set(_studio_assets "${CMAKE_CURRENT_SOURCE_DIR}/assets")
    set(_studio_compiler "${CMAKE_BINARY_DIR}/mmltk-studio-compiler")
    set(_studio_cap "${CMAKE_BINARY_DIR}/studio.cap")
    file(GLOB_RECURSE _studio_sources CONFIGURE_DEPENDS LIST_DIRECTORIES false
        "${CMAKE_CURRENT_SOURCE_DIR}/studio-compiler/src/*.rs")
    file(GLOB_RECURSE _studio_site CONFIGURE_DEPENDS LIST_DIRECTORIES false
        "${CMAKE_CURRENT_SOURCE_DIR}/site/*")
    file(GLOB_RECURSE _asset_inputs CONFIGURE_DEPENDS LIST_DIRECTORIES false
        "${_studio_assets}/*")
    # Changes to directory membership must invalidate the last successful
    # generation even when an imported file disappeared.
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/studio.sources"
        CONTENT "${_studio_sources}\n${_studio_site}\n${_asset_inputs}\n")
    set(_studio_fetch
        "${MMLTK_CARGO_EXECUTABLE}" fetch --manifest-path "${_studio_manifest}"
        --locked --target x86_64-unknown-linux-gnu)
    set(_studio_inputs ${_workspace_inputs} ${_studio_sources})
    set(_studio_outputs
        "${_studio_dir}/studio.rs"
        "${_studio_dir}/studio.map.json"
        "${_studio_dir}/studio.inputs.json"
        "${_studio_dir}/studio.rgba"
        "${_studio_dir}/studio.cap"
        "${_studio_cap}")
    add_custom_command(
        OUTPUT ${_studio_compiler}
        COMMAND ${_studio_fetch}
        COMMAND "${CMAKE_COMMAND}" -E env CARGO_PROFILE_RELEASE_STRIP=symbols
            "${MMLTK_CARGO_EXECUTABLE}" build --manifest-path "${_studio_manifest}"
            --release --locked --frozen
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "$ENV{CARGO_TARGET_DIR}/release/mmltk-studio-compiler" "${_studio_compiler}"
        DEPENDS ${_studio_inputs} "${CMAKE_CURRENT_BINARY_DIR}/studio.sources"
        DEPENDS_EXPLICIT_ONLY
        WORKING_DIRECTORY "${MMLTK_FRONTEND_ICED_SOURCE_DIR}"
        VERBATIM)
    set(_studio_mounts
        --mount owner:components/ModelSelector.studio.html
        --mount components/Output.studio.html
        --mount overlays/SystemInfo.studio.html
        --mount overlays/Settings.studio.html
        --mount owner:overlays/Diagnostics.studio.html
        --mount overlays/FileDialog.studio.html
        --mount Shell.studio.html
        --mount overlays/OverlayStack.studio.html
        --mount overlays/ModalLayer.studio.html
        --mount overlays/StatusTrigger.studio.html
        --mount overlays/StatusButton.studio.html
        --mount overlays/StatusPanel.studio.html
        --mount overlays/StatusNotice.studio.html
        --mount overlays/ResetConfirmation.studio.html
        --mount components/Card.studio.html
        --mount components/ModelFrame.studio.html
        --mount components/ImageAssist.studio.html
        --mount components/Loading.studio.html
        --mount components/OverlayControls.studio.html
        --mount components/WorkflowSetup.studio.html
        --mount fixtures/TrainingSources.studio.html
        --mount components/Deployment.studio.html
        --mount components/Devices.studio.html
        --mount fixtures/DatasetFixture.studio.html
        --mount pages/Live/LiveRegions.studio.html
        --mount pages/Live/LiveAssist.studio.html
        --mount pages/Live/LiveRetention.studio.html
        --mount pages/Live/LiveSamples.studio.html
        --mount pages/Live/LiveTiming.studio.html
        --mount pages/Live/TimingHeader.studio.html
        --mount pages/Train/MetricSelection.studio.html
        --mount pages/Train/MetricBlank.studio.html
        --mount pages/Train/ChartViewport.studio.html
        --mount pages/Train/MetricPage.studio.html
        --mount pages/Train/MetricInspector.studio.html
        --mount pages/Train/WaitingPlot.studio.html
        --mount pages/Train/PlotFrame.studio.html
        --mount pages/Train/MetricTitle.studio.html
        --mount pages/Train/MetricPlots.studio.html
        --mount components/ViewerGroups.studio.html
        --mount pages/Live/CropStrip.studio.html
        --mount pages/Live/CropRouting.studio.html
        --mount pages/Live/LivePreview.studio.html
        --mount pages/Live/LiveTools.studio.html
        --mount pages/Live/LiveClasses.studio.html
        --mount components/AspectOptions.studio.html
        --mount components/ViewerPanel.studio.html
        --mount components/ToolButton.studio.html
        --mount components/UpscaleRow.studio.html
        --mount components/ImageTools.studio.html
        --mount components/UpscaleOptions.studio.html
        --mount pages/Explore/ExploreDataset.studio.html
        --mount pages/Explore/ExploreDetails.studio.html
        --mount pages/Explore/ExploreFrame.studio.html
        --mount pages/Explore/ExploreGallery.studio.html
        --mount pages/Explore/ExploreSource.studio.html
        --mount pages/Explore/GalleryReadiness.studio.html
        --mount pages/Explore/GalleryRows.studio.html
        --mount pages/Explore/GalleryToolbar.studio.html
        --mount pages/Explore/GalleryViewport.studio.html
        --mount pages/Annotate/AnnotationSetup.studio.html
        --mount pages/Annotate/AnnotationImage.studio.html
        --mount pages/Annotate/AnnotationCanvas.studio.html
        --mount pages/Annotate/AnnotationInspector.studio.html
        --mount pages/Annotate/AnnotationProperties.studio.html
        --mount pages/Annotate/AnnotationTimeline.studio.html
        --mount pages/Annotate/AnnotationToolbar.studio.html
        --mount pages/Annotate/AnnotationReview.studio.html
        --mount pages/Live.studio.html
        --mount pages/Live/LiveProfiles.studio.html
        --mount pages/Live/LiveTracking.studio.html
        --mount pages/Live/LiveCapture.studio.html
        --mount pages/Live/LiveEngine.studio.html
        --mount pages/Live/LiveWorkspace.studio.html
        --mount components/EditorSurface.studio.html
        --mount components/BoundedSurface.studio.html
        --mount components/SurfaceContent.studio.html
        --mount components/RunCards.studio.html
        --mount components/EditorWorkspace.studio.html
        --mount components/WorkflowOptions.studio.html
        --mount components/Navigation.studio.html
        --mount pages/Train.studio.html
        --mount pages/Predict/PredictionOutput.studio.html
        --mount pages/Predict/PredictionWorkspace.studio.html
        --mount pages/Predict/Playback.studio.html
        --mount pages/Predict/PredictionSettings.studio.html
        --mount pages/Predict.studio.html
        --mount pages/Validate/ValidationFit.studio.html
        --mount pages/Validate/ValidationControls.studio.html
        --mount pages/Validate/ValidationDetail.studio.html
        --mount pages/Validate/ValidationWorkspace.studio.html
        --mount pages/Validate/ValidationResults.studio.html
        --mount pages/Validate/ValidationSettings.studio.html
        --mount pages/Validate.studio.html
        --mount pages/Export/Packaging.studio.html
        --mount pages/Export.studio.html
        --mount pages/Train/TrainOutput.studio.html
        --mount pages/Train/TrainingBasics.studio.html
        --mount pages/Train/TrainSettings.studio.html
        --mount pages/Train/TrainingUnavailable.studio.html
        --mount pages/Train/DatasetSettings.studio.html
        --mount pages/Train/TrainDataset.studio.html
        --mount pages/Train/TrainAdvanced.studio.html
        --mount pages/Train/TrainWorkspace.studio.html
        --mount pages/Train/CompileProgress.studio.html
        --mount pages/Train/TrainProgress.studio.html
        --mount pages/Train/RemoteTraining.studio.html
        --mount components/RunAction.studio.html)
    add_custom_command(
        OUTPUT ${_studio_outputs}
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${_studio_dir}"
        COMMAND "${_studio_compiler}" --prepare --entry "${_studio_entry}" --assets "${_studio_assets}"
            ${_studio_mounts} --out-dir "${_studio_dir}"
        # Stage a regular file outside the served bundle for the Release inventory.
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_studio_dir}/studio.cap" "${_studio_cap}"
        DEPENDS "${_studio_compiler}" ${_studio_site} ${_asset_inputs} "${CMAKE_CURRENT_BINARY_DIR}/studio.sources"
        DEPENDS_EXPLICIT_ONLY
        WORKING_DIRECTORY "${MMLTK_FRONTEND_ICED_SOURCE_DIR}"
        VERBATIM)
    # CONFIGURE_DEPENDS refreshes the lists. Stable membership files also
    # invalidate Ninja outputs for deletions and additions with old mtimes.
    set(_wasm_sources ${_app_sources})
    list(FILTER _app_sources EXCLUDE REGEX "[.]mjs$")
    list(FILTER _wasm_sources EXCLUDE REGEX "/(bin/|test_support[.]rs$|([^/]+_)?tests([.]rs$|/))")
    set(_studio_layout ${_studio_sources})
    list(FILTER _studio_layout INCLUDE REGEX "/studio-compiler/src/layout([.]rs$|/)")
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/frontend.sources"
        CONTENT "$ENV{MMLTK_TOOLCHAIN_ID}\n$ENV{CARGO_TARGET_DIR}\n${_wasm_sources}\n${_studio_layout}\n${_asset_inputs}\n${_mmltk_iced_inputs}\n")
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/host.sources"
        CONTENT "${_app_sources}\n${_host_sources}\n")
    set(_shared_inputs
        ${_workspace_inputs} ${_mmltk_iced_inputs} ${_studio_outputs} ${_studio_layout} ${_asset_inputs}
        "${CMAKE_CURRENT_BINARY_DIR}/frontend.sources"
        "${CMAKE_SOURCE_DIR}/third_party/firefox/gfx/wgpu_bindings/src/mmltk_workspace_texture_claim.rs"
        "${MMLTK_APPLICATION_BINDINGS}")
    set(_host_inputs
        ${_shared_inputs} ${_app_sources} ${_host_sources} ${_studio_sources} ${_studio_site}
        "${CMAKE_CURRENT_BINARY_DIR}/host.sources"
        "${CMAKE_CURRENT_BINARY_DIR}/studio.sources"
        "${MMLTK_BROWSER_PROTOCOL_V17_CLIENT_FIXTURE}"
        "${MMLTK_BROWSER_PROTOCOL_V17_SERVER_FIXTURE}")
    set(_bundle_inputs
        ${_shared_inputs} ${_wasm_sources}
        "${MMLTK_BROWSER_PROTOCOL_MARKER}"
        "${CMAKE_CURRENT_SOURCE_DIR}/Trunk.toml"
        "${CMAKE_CURRENT_SOURCE_DIR}/index.html"
        "${CMAKE_CURRENT_SOURCE_DIR}/wasm-opt-wrapper")
    set(_studio_diagnostics "${_studio_compiler}" --map-errors "${_studio_dir}/studio.map.json" --)
    set(_bundle_environment
        "MMLTK_APPLICATION_BINDINGS_PATH=${MMLTK_APPLICATION_BINDINGS}"
        "MMLTK_STUDIO_PATH=${_studio_dir}/studio.rs")
    set(_mmltk_frontend_environment ${_bundle_environment}
        "MMLTK_PROTOCOL_V17_CLIENT_FIXTURE_PATH=${MMLTK_BROWSER_PROTOCOL_V17_CLIENT_FIXTURE}"
        "MMLTK_PROTOCOL_V17_SERVER_FIXTURE_PATH=${MMLTK_BROWSER_PROTOCOL_V17_SERVER_FIXTURE}")

    mmltk_add_protocol_fixture("${MMLTK_BROWSER_PROTOCOL_V17_CLIENT_FIXTURE}"
        PREPARE "${MMLTK_CARGO_EXECUTABLE}" fetch
            --manifest-path "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/Cargo.toml"
            --locked
            --target x86_64-unknown-linux-gnu
        COMMAND "${CMAKE_COMMAND}" -E env
            "MMLTK_APPLICATION_BINDINGS_PATH=${MMLTK_APPLICATION_BINDINGS}"
            "MMLTK_PROTOCOL_V17_SERVER_FIXTURE_PATH=${MMLTK_BROWSER_PROTOCOL_V17_SERVER_FIXTURE}"
            "${MMLTK_CARGO_EXECUTABLE}" run
            --manifest-path "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/Cargo.toml"
            --locked
            --frozen
            --bin protocol_v17_client_fixture
            --
        DEPENDS
            "${MMLTK_APPLICATION_BINDINGS}"
            "${MMLTK_BROWSER_PROTOCOL_V17_SERVER_FIXTURE}"
            ${_workspace_inputs}
            "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/src/lib.rs"
            "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/src/application_codec.rs"
            "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/src/generated.rs"
            "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/src/generated/settings_binding.rs"
            "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/src/protocol/mod.rs"
            "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/src/protocol/client_records.rs"
            "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/src/protocol/cbor.rs"
            "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/src/protocol/records.rs"
            "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/src/bin/protocol_v17_client_fixture.rs")
    add_custom_target(mmltk_frontend_iced_protocol_v17_client_fixture
        DEPENDS "${MMLTK_BROWSER_PROTOCOL_V17_CLIENT_FIXTURE}")
    add_custom_target(mmltk_protocol_v17_generation
        DEPENDS
            mmltk_controller_browser_protocol_v17_boundary
            mmltk_frontend_iced_protocol_v17_client_fixture)

    set(_artifact_script "${CMAKE_CURRENT_SOURCE_DIR}/build_artifacts.cmake")
    set(_host_stamp "${CMAKE_CURRENT_BINARY_DIR}/host.stamp")
    # Keep rendered compiler diagnostics on stderr, including Studio mappings.
    # Capture only Cargo's machine-readable artifact records on stdout.
    set(_capture_artifacts bash -ec [=[exec "$@" --message-format=json-render-diagnostics > "$0"]=])
    add_custom_command(
        OUTPUT "${_host_stamp}"
        COMMAND "${CMAKE_COMMAND}" -E rm -f "${_host_stamp}"
        COMMAND "${CMAKE_COMMAND}" -E env
            ${_mmltk_frontend_environment}
            "${MMLTK_CARGO_EXECUTABLE}" metadata
            --locked
            --frozen
            --format-version 1
            --no-deps
        COMMAND "${CMAKE_COMMAND}" -E env
            ${_mmltk_frontend_environment}
            "${MMLTK_CARGO_EXECUTABLE}" fmt
            --manifest-path "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/Cargo.toml"
            --package mmltk-browser-app
            --package mmltk-studio-compiler
            --package mmltk-phone
            --
            --check
        COMMAND "${CMAKE_COMMAND}" -E env
            ${_mmltk_frontend_environment}
            ${_capture_artifacts} "${_host_stamp}.workspace"
            ${_studio_diagnostics}
            "${MMLTK_CARGO_EXECUTABLE}" test
            --manifest-path "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/Cargo.toml"
            --package mmltk-browser-app
            --package mmltk-studio-compiler
            --package mmltk-phone
            --package iced_plot
            --locked
            --frozen
            --no-run
        COMMAND "${CMAKE_COMMAND}" -E env
            ${_mmltk_frontend_environment}
            ${_capture_artifacts} "${_host_stamp}.widgets"
            "${MMLTK_CARGO_EXECUTABLE}" test
            --manifest-path "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/Cargo.toml"
            --package iced_aw
            --lib
            --no-default-features
            --features number_input,selection_list
            --locked
            --frozen
            --no-run
        COMMAND "${CMAKE_COMMAND}" "-DSTAMP=${_host_stamp}" -P "${_artifact_script}"
        DEPENDS ${_host_inputs} "${_artifact_script}"
        DEPFILE "${_host_stamp}.d"
        WORKING_DIRECTORY "${MMLTK_FRONTEND_ICED_SOURCE_DIR}"
        VERBATIM
    )
    add_custom_target(mmltk_frontend_iced_check DEPENDS "${_host_stamp}")
    add_dependencies(mmltk_frontend_iced_check mmltk_controller_browser_protocol_v17_boundary)

    set(_mmltk_frontend_test_packages mmltk-browser-app mmltk-studio-compiler mmltk-phone iced_plot iced_aw)
    if(MMLTK_ICED_TEST_PACKAGE AND NOT MMLTK_ICED_TEST_PACKAGE IN_LIST _mmltk_frontend_test_packages)
        message(FATAL_ERROR "Unsupported frontend test package: ${MMLTK_ICED_TEST_PACKAGE}")
    endif()
    set(_mmltk_frontend_test_commands)
    set(_mmltk_frontend_test_inputs ${_host_inputs} ${_bundle_inputs})
    list(REMOVE_DUPLICATES _mmltk_frontend_test_inputs)
    set(_mmltk_frontend_test_dependencies mmltk_controller_browser_protocol_v17_boundary
        mmltk_frontend_iced_publisher)
    set(_studio_test_diagnostics ${_studio_diagnostics})
    if(NOT "${MMLTK_ICED_JS_TEST_PATTERN}" STREQUAL "")
        # Node imports source modules directly. Bundle tests supply their own
        # protocol marker and run the native publisher against fixture files.
        set(_mmltk_frontend_test_inputs)
        set(_mmltk_frontend_test_dependencies mmltk_frontend_iced_publisher)
    elseif(MMLTK_ICED_TEST_PACKAGE STREQUAL "mmltk-phone")
        set(_mmltk_frontend_test_inputs)
        set(_mmltk_frontend_test_dependencies)
        list(APPEND _mmltk_frontend_test_commands COMMAND ${_studio_fetch})
    elseif(MMLTK_ICED_TEST_PACKAGE STREQUAL "mmltk-studio-compiler" AND
           NOT MMLTK_ICED_TEST_ARGUMENTS MATCHES "compile-fail-tests|all-features")
        # Compile-fail cases also check generated application code on native and Wasm.
        set(_mmltk_frontend_test_inputs ${_studio_inputs})
        set(_mmltk_frontend_test_dependencies)
        set(_studio_test_diagnostics)
        list(APPEND _mmltk_frontend_test_commands COMMAND ${_studio_fetch})
    endif()
    if(NOT MMLTK_ICED_TEST_PACKAGE)
        set(_mmltk_frontend_js_arguments)
        if(NOT "${MMLTK_ICED_JS_TEST_PATTERN}" STREQUAL "")
            list(APPEND _mmltk_frontend_js_arguments "--test-name-pattern=${MMLTK_ICED_JS_TEST_PATTERN}")
        endif()
        list(APPEND _mmltk_frontend_test_commands
            COMMAND "${CMAKE_COMMAND}" -E env
                "MMLTK_BROWSER_BUNDLE_PUBLISHER=$<TARGET_FILE:mmltk_frontend_iced_publisher>"
                "${MMLTK_FRONTEND_NODE_EXECUTABLE}" --test
                ${_mmltk_frontend_js_arguments}
                "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/tests/phone.test.mjs"
                "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/tests/browser_bundle.test.mjs"
                "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/tests/integration_control.test.mjs"
                "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/tests/workspace_graphics.test.mjs"
                "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/tests/graphics_recovery.test.mjs"
                "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/tests/gui_inspector.test.mjs"
        )
    endif()
    # Both Cargo test commands inherit the driver's RUST_TEST_THREADS at
    # execution time. Keep the worker budget out of the cached test arguments.
    if("${MMLTK_ICED_JS_TEST_PATTERN}" STREQUAL "" AND NOT MMLTK_ICED_TEST_PACKAGE STREQUAL "iced_aw")
        if(MMLTK_ICED_TEST_PACKAGE)
            set(_mmltk_frontend_cargo_packages --package "${MMLTK_ICED_TEST_PACKAGE}")
        else()
            set(_mmltk_frontend_cargo_packages --package mmltk-browser-app --package mmltk-studio-compiler --package mmltk-phone
                --features mmltk-studio-compiler/compile-fail-tests --package iced_plot)
        endif()
        if(NOT MMLTK_ICED_TEST_PACKAGE OR MMLTK_ICED_TEST_PACKAGE STREQUAL "mmltk-studio-compiler")
            list(JOIN _studio_mounts "|" _studio_test_mounts)
            set(_studio_test_environment
                "MMLTK_STUDIO_ENTRY=${_studio_entry}"
                "MMLTK_STUDIO_ASSETS=${_studio_assets}"
                "MMLTK_STUDIO_MOUNTS=${_studio_test_mounts}")
        endif()
        list(APPEND _mmltk_frontend_test_commands
            COMMAND "${CMAKE_COMMAND}" -E env
                ${_mmltk_frontend_environment}
                ${_studio_test_environment}
                ${_studio_test_diagnostics}
                "${MMLTK_CARGO_EXECUTABLE}" test
                --manifest-path "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/Cargo.toml"
                ${_mmltk_frontend_cargo_packages}
                --locked
                --frozen
                ${MMLTK_ICED_TEST_ARGUMENTS}
        )
    endif()
    if("${MMLTK_ICED_JS_TEST_PATTERN}" STREQUAL "" AND (NOT MMLTK_ICED_TEST_PACKAGE OR MMLTK_ICED_TEST_PACKAGE STREQUAL "iced_aw"))
        list(APPEND _mmltk_frontend_test_commands
            COMMAND "${CMAKE_COMMAND}" -E env
                ${_mmltk_frontend_environment}
                "${MMLTK_CARGO_EXECUTABLE}" test
                --manifest-path "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/Cargo.toml"
                --package iced_aw
                --lib
                --no-default-features
                --features number_input,selection_list
                --locked
                --frozen
                ${MMLTK_ICED_TEST_ARGUMENTS}
        )
    endif()
    add_custom_target(mmltk_frontend_iced_tests
        ${_mmltk_frontend_test_commands}
        DEPENDS
            ${_mmltk_frontend_test_inputs}
        WORKING_DIRECTORY "${MMLTK_FRONTEND_ICED_SOURCE_DIR}"
        VERBATIM
    )
    if(_mmltk_frontend_test_dependencies)
        add_dependencies(mmltk_frontend_iced_tests ${_mmltk_frontend_test_dependencies})
    endif()

    set(_mmltk_frontend_dist_next_dir
        "${CMAKE_BINARY_DIR}/frontend/iced/dist.next")
    set(_mmltk_frontend_build_stamp
        "${CMAKE_BINARY_DIR}/frontend/iced/build.stamp")
    add_custom_command(
        OUTPUT "${_mmltk_frontend_build_stamp}"
        BYPRODUCTS "${MMLTK_FRONTEND_ICED_DIST_DIR}/index.html"
        COMMAND "${CMAKE_COMMAND}" -E rm -f "${_mmltk_frontend_build_stamp}"
        COMMAND "${CMAKE_COMMAND}" -E rm -rf
            "${_mmltk_frontend_dist_next_dir}"
        COMMAND "${MMLTK_CARGO_EXECUTABLE}" fetch
            --manifest-path "${MMLTK_FRONTEND_ICED_SOURCE_DIR}/Cargo.toml"
            --locked
            --target wasm32-unknown-unknown
        COMMAND "${CMAKE_COMMAND}" -E env
            "PATH=/usr/local/bin:$ENV{PATH}"
            ${_bundle_environment}
            ${_studio_diagnostics}
            "${MMLTK_TRUNK_EXECUTABLE}" build
            --release
            --locked
            --frozen
            --dist "${_mmltk_frontend_dist_next_dir}"
        COMMAND "$<TARGET_FILE:mmltk_frontend_iced_publisher>"
            publish
            "${_mmltk_frontend_dist_next_dir}"
            "${MMLTK_FRONTEND_ICED_DIST_DIR}"
            "${MMLTK_BROWSER_PROTOCOL_MARKER}"
        COMMAND "${CMAKE_COMMAND}" "-DSTAMP=${_mmltk_frontend_build_stamp}"
            "-DDIST=${MMLTK_FRONTEND_ICED_DIST_DIR}" -P "${_artifact_script}"
        DEPENDS
            mmltk_frontend_iced_publisher
            ${_bundle_inputs} "${_artifact_script}"
        DEPFILE "${_mmltk_frontend_build_stamp}.d"
        DEPENDS_EXPLICIT_ONLY
        WORKING_DIRECTORY "${MMLTK_FRONTEND_ICED_SOURCE_DIR}"
        VERBATIM
    )
    add_custom_target(mmltk_frontend_iced_bundle ALL
        DEPENDS "${_mmltk_frontend_build_stamp}"
    )
    add_dependencies(mmltk_frontend_iced_bundle mmltk_generate_application_bindings)
    add_dependencies(mmltk_frontend_iced mmltk_frontend_iced_bundle)

    string(CONCAT _mmltk_frontend_install_code
        "foreach(_mmltk_frontend_output IN ITEMS\n"
        "    \"${_mmltk_frontend_build_stamp}\"\n"
        "    \"${MMLTK_FRONTEND_ICED_DIST_DIR}/index.html\")\n"
        "  if(NOT EXISTS \"\${_mmltk_frontend_output}\")\n"
        "    message(FATAL_ERROR\n"
        "      \"Iced frontend graph output is missing: \${_mmltk_frontend_output}\")\n"
        "  endif()\n"
        "endforeach()\n"
        "file(GLOB _mmltk_frontend_wasm\n"
        "  \"${MMLTK_FRONTEND_ICED_DIST_DIR}/*.wasm\")\n"
        "file(GLOB _mmltk_frontend_javascript\n"
        "  \"${MMLTK_FRONTEND_ICED_DIST_DIR}/*.js\")\n"
        "if(NOT _mmltk_frontend_wasm OR NOT _mmltk_frontend_javascript)\n"
        "  message(FATAL_ERROR\n"
        "    \"Iced frontend graph did not produce a usable JavaScript/Wasm bundle\")\n"
        "endif()\n"
    )
    install(CODE "${_mmltk_frontend_install_code}")
    install(PROGRAMS "${_studio_compiler}" DESTINATION "${CMAKE_INSTALL_BINDIR}")
    install(FILES "${_studio_cap}" DESTINATION "${CMAKE_INSTALL_BINDIR}")
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/dejavu/LICENSE"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/mmltk/dejavu")
    install(DIRECTORY "${MMLTK_FRONTEND_ICED_DIST_DIR}/"
        DESTINATION "${MMLTK_INSTALL_BROWSER_APPDIR}"
    )
    install(FILES "${MMLTK_BROWSER_PROTOCOL_MARKER}"
        DESTINATION "${MMLTK_INSTALL_BROWSER_APPDIR}"
    )
else()
    add_custom_target(mmltk_frontend_iced_check)
    add_custom_target(mmltk_frontend_iced_tests)
endif()
