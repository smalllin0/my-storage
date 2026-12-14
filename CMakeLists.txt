idf_component_register(
    SRCS
        "src/my_storage_manager.cpp"
    INCLUDE_DIRS
        "include"
    REQUIRES
        "my-nvs"
        "reflect_cpp"   # espp/reflect_cpp：header-only 反射核心，编译期生成字段元数据
)

# reflect_cpp 要求 C++23+；IDF 6.1 工具链默认 gnu++26，这里显式钉到 23 下限。
# 注意这是 PRIVATE：模板头会在 my-wifi 等依赖方的 TU 里实例化，那些 TU 用的是
# 工具链全局默认标准（本机 gnu++26），已满足要求。
target_compile_features(${COMPONENT_LIB} PRIVATE cxx_std_23)