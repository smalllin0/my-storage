idf_component_register(
    SRCS
        "my_storage_manager.cpp"
    INCLUDE_DIRS
        "include"
    REQUIRES
        "my-nvs"
)

#target_compile_features(${COMPONENT_LIB} PRIVATE cxx_std_20)