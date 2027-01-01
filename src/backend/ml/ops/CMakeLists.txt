include(MmltkComponent)

mmltk_add_static_component(mmltk::backend::ml::ops)
mmltk_register_ordinary_sources(mmltk_backend_ml_ops
    box_iou.cu)
target_include_directories(mmltk_backend_ml_ops PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(mmltk_backend_ml_ops
    PRIVATE
        mmltk::frameworks::gpu
        CUDA::cudart
)
mmltk_enable_torch(mmltk_backend_ml_ops PUBLIC)
mmltk_target_cuda_device_link(mmltk_backend_ml_ops)

mmltk_register_headers(mmltk_backend_ml_ops PUBLIC box_iou.h box_geometry.cuh)
