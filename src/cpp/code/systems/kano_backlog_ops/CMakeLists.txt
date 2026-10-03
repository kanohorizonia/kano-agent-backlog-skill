add_library(kano_backlog_ops STATIC)

# The CLI uses the existing Pixi zlib for bounded raw DEFLATE. Keep the
# standalone Windows binary independent of a developer environment's DLLs.
if(WIN32)
    set(ZLIB_USE_STATIC_LIBS ON)
    if(NOT ZLIB_ROOT AND DEFINED ENV{CONDA_PREFIX})
        set(ZLIB_ROOT "$ENV{CONDA_PREFIX}/Library")
    endif()
endif()
find_package(ZLIB REQUIRED)

target_sources(kano_backlog_ops
  PRIVATE
    artifact/public/kano/backlog_ops/artifact/artifact_ops.hpp
    artifact/private/artifact_store.hpp
    artifact/private/artifact_store.cpp
    artifact/private/artifact_files.cpp
    artifact/private/artifact_zip.cpp
    artifact/private/artifact_ops.cpp
    workitem/public/kano/backlog_ops/workitem/workitem_ops.hpp
    workitem/private/workitem_ops.cpp
    view/public/kano/backlog_ops/view/view_ops.hpp
    view/private/view_ops.cpp
    index/public/kano/backlog_ops/index/backlog_index.hpp
    index/private/backlog_index.cpp
    index/private/change_probe.hpp
    index/private/change_probe.cpp
    templates/public/kano/backlog_ops/templates/template_ops.hpp
    templates/private/template_ops.cpp
    topic/public/kano/backlog_ops/topic/topic_ops.hpp
    topic/private/topic_ops.cpp
    workset/public/kano/backlog_ops/workset/workset_ops.hpp
    workset/private/workset_ops.cpp
    orchestration/public/kano/backlog_ops/orchestration/orchestration_ops.hpp
    orchestration/private/orchestration_ops.cpp
    config/public/kano/backlog_ops/config/config_ops.hpp
    config/private/config_ops.cpp
    doctor/public/kano/backlog_ops/doctor/doctor_ops.hpp
    doctor/private/doctor_ops.cpp
    integrity/public/kano/backlog_ops/integrity/integrity_ops.hpp
    integrity/private/integrity_ops.cpp
    relation/public/kano/backlog_ops/relation/relation_ops.hpp
    relation/private/relation_ops.cpp
    migration/public/kano/backlog_ops/migration/migration_ops.hpp
    migration/private/migration_ops.cpp
    prefix_migration/public/kano/backlog_ops/prefix_migration/prefix_migration_ops.hpp
    prefix_migration/private/prefix_migration_ops.cpp
    product_relocation/public/kano/backlog_ops/product_relocation/product_relocation_ops.hpp
    product_relocation/private/product_relocation_ops.cpp
    product_registration/public/kano/backlog_ops/product_registration/product_registration_ops.hpp
    product_registration/private/product_registration_ops.cpp
)

add_library(kano::backlog_ops ALIAS kano_backlog_ops)

target_compile_features(kano_backlog_ops PUBLIC cxx_std_23)
set_target_properties(kano_backlog_ops PROPERTIES CXX_SCAN_FOR_MODULES OFF)

target_include_directories(kano_backlog_ops
    PUBLIC
      artifact/public
      workitem/public
      view/public
      index/public
      templates/public
      topic/public
      workset/public
      orchestration/public
      config/public
      doctor/public
      integrity/public
      relation/public
      migration/public
      prefix_migration/public
      product_relocation/public
      product_registration/public
    PRIVATE
      workitem/private
      view/private
      index/private
      templates/private
      topic/private
      workset/private
      orchestration/private
      config/private
      doctor/private
      integrity/private
      relation/private
      migration/private
      prefix_migration/private
      product_relocation/private
      product_registration/private
)

target_link_libraries(kano_backlog_ops 
    PRIVATE
      KanoInfra::process
      ZLIB::ZLIB
    PUBLIC 
      kano::backlog_core
      KanoInfra::process
      ${_sqlite3_target}
      ${_jsoncpp_target}
      tomlplusplus::tomlplusplus
)

target_include_directories(kano_backlog_ops
    PRIVATE
      ${_jsoncpp_include_dir}
)
