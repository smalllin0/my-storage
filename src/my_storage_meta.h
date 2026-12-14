#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

// 反射核心来自 espp/reflect_cpp（header-only，不引入序列化后端，要求 C++23）。
//
// 必须在包含 rfl 头之前打开这个开关：否则 reflect-cpp 会把 char[32] 之类的
// C 数组按聚合初始化的实参个数拆成 32 个字段。放在头文件最前面，保证所有
// 包含本头的翻译单元得到一致定义，避免 ODR 违规。
#ifndef REFLECT_CPP_C_ARRAYS_OR_INHERITANCE
#define REFLECT_CPP_C_ARRAYS_OR_INHERITANCE 1
#endif
#include <rfl/num_fields.hpp>
#include <rfl/to_view.hpp>

/// @brief 字段字节数（有符号，便于在校验失败时用 -1 表达异常）
using FieldSize = int16_t;
/// @brief 结构体字段数量
using FieldCount = uint16_t;

/// @brief 字段在 NVS 中的存储类型；与 FieldSize 一起写入元信息区
enum FieldType : uint8_t {
    kNormal_1,      // 1 字节标量（char / int8_t / uint8_t / bool）
    kNormal_2,      // 2 字节标量
    kNormal_4,      // 4 字节标量（含 32 位浮点，按位模式原样存取）
    kNormal_8,      // 8 字节标量（含 double，按位模式原样存取）
    kArgStruct,     // 长度 + 堆缓冲区的变长参数块，仅支持 32 位指针
    kString,        // std::string，走 NVS 字符串接口
    kArray_Char,    // char[N]，按以 '\0' 结尾的字符串存取
    kArray_Blob,    // 其它定长数组，按二进制块存取
    kUnsupport      // 不支持的类型（getFieldType 的失败返回值）
};

/// @brief 变长参数块：len 为有效字节数，data 由组件 new[]/delete[] 管理
/// @note 仅支持 32 位目标（void* 为 4 字节）
struct ArgStruct {
    uint32_t    len{0};
    void*       data{nullptr};
    _Static_assert(sizeof(void*) == 4, "ArgStruct only support 32 bits.");
};

/// @brief 单个字段的元信息
struct FieldMeta {
    FieldType       type{kUnsupport};   // 存储类型
    FieldSize       size{0};            // 字段字节数（sizeof）
    size_t          offset{0};          // 相对结构体起始地址的偏移
    std::string_view name{};            // 反射得到的字段名；仅内存元信息，不写入 NVS
    constexpr FieldMeta() = default;
    constexpr FieldMeta(FieldType t, FieldSize s, size_t o, std::string_view n = {})
        : type(t), size(s), offset(o), name(n) {}
};

/// @brief 一个 Item 类型的完整元信息
/// @note fields 指向的数组必须与 StructMeta 本身同生命周期（MakeMeta 用 static 保证）
struct StructMeta {
    FieldCount                  count{0};       // 字段数量
    FieldSize                   total_size{0};  // sizeof(Item)
    std::span<const FieldMeta>  fields{};       // 字段元信息列表，顺序即声明顺序
    constexpr StructMeta() = default;
    constexpr StructMeta(const FieldMeta* list, FieldCount count, FieldSize size)
        : count(count)
        , total_size(size)
        , fields(list, count) {}
};

namespace my_storage {

/// @brief 把 C++ 字段类型映射到 NVS 存储类型
/// @return 无法识别（如自定义类型或非常见长度）时返回 kUnsupport
template<typename T>
constexpr FieldType getFieldType() {
    using Type = std::remove_cv_t<T>;

    if constexpr (std::is_same_v<Type, std::string>) {
        return kString;
    }
    if constexpr (std::is_same_v<Type, ArgStruct>) {
        return kArgStruct;
    }
    if constexpr (std::is_array_v<Type>) {
        using ElementType = std::remove_cv_t<std::remove_extent_t<Type>>;
        if constexpr (std::is_same_v<ElementType, char>) {
            return kArray_Char;
        } else {
            return kArray_Blob;
        }
    }
    constexpr size_t size = sizeof(Type);
    switch (size) {
      case 1: return kNormal_1;
      case 2: return kNormal_2;
      case 4: return kNormal_4;
      case 8: return kNormal_8;
    }
    return kUnsupport;
}

/// @brief 由反射为 Item 自动生成结构元信息（字段名 / 类型 / 大小 / 偏移）
/// @note 只计算一次：static 局部缓存，span 指向同样 static 的数组，生命周期覆盖进程。
///       要求 Item 是可默认构造的 aggregate（reflect_cpp 的约束，也是组件一贯要求）。
///       返回的 name 指向编译期字符串字面量，无需保活。
template <typename Item>
const StructMeta& MakeMeta() {
    static const StructMeta meta = [] {
        constexpr size_t n = rfl::num_fields<Item>;
        static_assert(n > 0, "MyStorage requires at least one field.");
        static_assert(n <= static_cast<size_t>(UINT16_MAX),
                      "Too many fields for FieldCount(uint16_t).");
        static std::array<FieldMeta, n> fields{};

        Item dummy{};                 // 仅用于取各字段地址差；不参与存储
        auto view = rfl::to_view(dummy);
        size_t i = 0;
        view.apply([&](auto& f) {
            using Raw = decltype(*f.value());
            using F = std::remove_cv_t<std::remove_reference_t<Raw>>;
            static_assert(getFieldType<F>() != kUnsupport,
                          "Unsupported field type for NVS storage!");
            fields[i] = FieldMeta{
                getFieldType<F>(),
                static_cast<FieldSize>(sizeof(F)),
                static_cast<size_t>(reinterpret_cast<const char*>(f.value()) -
                                    reinterpret_cast<const char*>(&dummy)),
                f.name()
            };
            ++i;
        });
        return StructMeta{fields.data(), static_cast<FieldCount>(i),
                          static_cast<FieldSize>(sizeof(Item))};
    }();
    return meta;
}

}  // namespace my_storage
