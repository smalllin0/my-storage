#pragma once

// 本文件只保留存储引擎的对外声明。
// - 反射元数据类型与工厂：my_storage_meta.h
// - 位图数据结构：my_storage_bitmap.h
// - 序列化 / 校验 / 差量写实现：my_storage_manager.cpp
#include "my_nvs.h"
#include "my_storage_meta.h"
#include "my_storage_bitmap.h"
#include <string>
#include <string_view>

/// @brief 结构化 NVS 存储引擎：负责位图管理、元信息校验、字段读写与差量写
class StorageManager {
public:
    StorageManager(const std::string& nspace, const std::string& prefix, const StructMeta& meta);
    ~StorageManager();

    BitmapIndex begin() const;
    BitmapIndex end() const;
    BitmapIndex next(BitmapIndex i) const;

    /// @brief 格式化该前缀对应的存储区（空位图 + Item 元信息）
    static esp_err_t Format(const std::string& nspace, const std::string& prefix, const StructMeta& meta);
    esp_err_t Clear();
    BitmapIndex Add(const void* addr);
    esp_err_t Read(BitmapIndex index, void* addr);
    esp_err_t Del(BitmapIndex index);
    esp_err_t Del(const Bitmap& mask);
    esp_err_t DifferWrite(BitmapIndex index, const void* old_ptr, const void* new_ptr);
    inline size_t GetSize() const { return space_; }
    inline size_t GetUsed() const { return used_; }
    inline esp_err_t Commit() { return nvs_.commit(); }
    inline Bitmap IndexToBitmap(BitmapIndex i) const { return Bitmap::Single(i); }

private:
    /// @brief 校验 NVS 里的元信息与当前 Item 布局是否一致
    /// @return 全部一致返回 true；任一项读取失败或不符返回 false（构造函数据此重新格式化）
    bool CheckMeta(const StructMeta& meta);

    /// @brief 读取全部位图 word；found 表示是否至少找到一个 word
    /// @note 兼容旧布局：新 word0 key 缺失时，尝试读旧的单 word key
    esp_err_t ReadBitmap(Bitmap& bm, bool& found);

    /// @brief 把位图的全部 word 写入 NVS
    esp_err_t WriteBitmap(const Bitmap& bm);

    /// @brief 索引是否落在 [0, CONFIG_MAX_STORAGE) 内（避免负数参与移位）
    inline bool IsValidIndex(BitmapIndex i) const {
        return i >= 0 && i < static_cast<BitmapIndex>(CONFIG_MAX_STORAGE);
    }

    /// @brief 由后缀拼出完整 NVS key（prefix_ + suffix）
    inline std::string Key(std::string_view suffix) const {
        return prefix_ + std::string(suffix);
    }

    BitmapIndex GetFreeIndex();
    esp_err_t ReadField(const std::string& key, FieldType field_type, void* data, FieldSize bytes = 0);
    esp_err_t WriteField(const std::string& key, FieldType field_type, const void* data, FieldSize bytes = 0);

    MyNVS           nvs_;           // NVS 访问句柄
    size_t          used_;          // 已占用记录数（与 bitmap_ 的置位数一致）
    size_t          space_;         // 容量上限（CONFIG_MAX_STORAGE）
    std::string     prefix_;        // 键前缀，区分同一命名空间下的不同 Item 类型
    Bitmap          bitmap_;        // 记录占用位图（数组，按 word 序列化）
    StructMeta      meta_;          // 当前 Item 的字段元信息（反射生成）
};
