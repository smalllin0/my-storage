#pragma once

#include "my_nvs.h"
#include "../src/my_storage_manager.h"   // 内部实现头：StorageManager / StructMeta 定义
#include <vector>
#include <esp_log.h>

#define CONFIG_NAMESPACE    "storage"           // 存储所用的 NVS 命名空间
#define CONFIG_MAX_ITEM     CONFIG_MAX_STORAGE  // 单个实例的记录容量上限

#define STORAGE_TAG "MyStorage"

/// @brief 结构化 NVS 存储：把 Item 结构体按字段拆散写入 NVS，支持位图管理、差量写与单条缓存
/// @tparam Item 可默认构造的 aggregate；字段类型由 espp/reflect_cpp 自动推导，
///              无需任何宏。支持的字段类型见 my_storage_manager.h 的 FieldType。
/// @note 构造时若 NVS 未格式化或元信息与 Item 布局不一致，会自动格式化（已有数据不保留）。
template <typename Item>
class MyStorage {
public:
    typedef void(*PrintItemFunc)(const Item& item);

    /// @param prefix NVS key 前缀，用于在同一命名空间下区分不同存储实例
    explicit MyStorage(std::string prefix);
    ~MyStorage();

    inline size_t GetSize() const { return storage_.GetSize(); }
    inline size_t GetUsed() const { return storage_.GetUsed(); }

    /// @brief 无条件写入一条记录（即使内容重复）
    bool Write(const Item& item);

    /// @brief 遍历并允许修改记录；谓词返回 true 时触发差量写回 NVS
    /// @param is_handle_first 为 true 时命中第一条即返回
    template <typename Predicate>
    bool ForeachMutable(Predicate pre, bool is_handle_first=true);

    /// @brief 只读遍历记录
    /// @param is_handle_first 为 true 时命中第一条即返回
    template <typename Predicate>
    bool ForeachReadOnly(Predicate pre, bool is_handle_first=true);

    /// @brief 存在匹配记录则更新，否则新增一条
    template <typename Predicate>
    bool Upsert(Predicate pre, const Item& upsert_item);

    /// @brief 读取第一条匹配记录到 item
    template <typename Predicate>
    bool Read(Predicate pre, Item& item);

    /// @brief 修改匹配记录（改内存并差量写回 NVS）
    /// @param is_handle_first 为 true 时只处理第一条
    template <typename Predicate>
    bool Modify(Predicate pre, bool is_handle_first=true);

    /// @brief 删除匹配记录
    /// @param is_del_first 为 true 时只删第一条
    template <typename Predicate>
    bool Del(Predicate pre, bool is_del_first=true);

    /// @brief 是否存在匹配记录
    template <typename Predicate>
    bool Find(Predicate pre);

    /// @brief 清空所有记录（含位图）
    bool Clear(void);

    /// @brief 把挂起的 NVS 写入一次性提交
    inline void Commit() { storage_.Commit(); }

    /// @brief 设置 Printf 使用的记录打印回调
    inline void SetPrintf(PrintItemFunc fn) {
        printf_ = fn;
    }
    /// @brief 用回调打印一条记录；未设置回调时输出警告
    inline void Printf(const Item& it) const {
        if (printf_) {
            printf_(it);
        } else {
            ESP_LOGW(STORAGE_TAG, "Set the printf function first.");
        }
    }

private:
    inline void InvalidAllCache() { cache_.valid = false; }
    inline void InvalidCacheByIndex(BitmapIndex index) {
        if (cache_.data.index == index) {
            cache_.valid = false;
        }
    }
    inline void InvalidCacheByMask(const Bitmap& mask) {
        for (BitmapIndex index = 0; index < static_cast<BitmapIndex>(CONFIG_MAX_STORAGE); ++index) {
            if (mask.Test(index)) {
                InvalidCacheByIndex(index);
            }
        }
    }

    /// @brief 单条记录缓存：读热点记录时避免重复访问 NVS
    /// @note 缓存项与位图索引绑定；记录被删除或改写后按索引/掩码失效
    struct CacheData {
        Item        item;       // 缓存的记录本体
        BitmapIndex index;      // 该记录在位图中的索引
    };
    struct Cache {
        bool        valid;      // 缓存是否有效
        CacheData   data;       // 当前仅缓存一条记录
    };
    Cache       cache_;

    StorageManager  storage_;   // 底层 NVS 存储引擎
    PrintItemFunc   printf_;    // 打印回调，可为 nullptr
};


template <typename Item>
MyStorage<Item>::MyStorage(std::string prefix)
    : storage_(CONFIG_NAMESPACE, prefix, my_storage::MakeMeta<Item>())
    , printf_(nullptr)
{
    cache_.valid = false;
    ESP_LOGI(STORAGE_TAG, "Init storage ... OK.");
}

template <typename Item>
MyStorage<Item>::~MyStorage()
{}

/// @brief 无条件增加一条记录（重复内容也写），成功后更新缓存
template <typename Item>
bool MyStorage<Item>::Write(const Item& item)
{
    auto used = GetUsed();
    auto space = GetSize();
    if(used >= space) {
        ESP_LOGE(STORAGE_TAG, "Storage is full. used/space: %lu/%lu", used, space);
        return false;
    } else {
        auto index  = storage_.Add(&item);
        if (index == CONFIG_MAX_STORAGE) {
            ESP_LOGE(STORAGE_TAG, "Write item failed.");
            return false;
        }
        // 缓存策略--增加策略
        cache_.valid = true;
        cache_.data.index = index;
        cache_.data.item = item;
    }
    return true;
}

/// @brief 遍历数据（缓存存在时）
/// @param pre 用户处理函数（返回true表示修改了数据）
/// @return 匹配成功时返回true
template <typename Item>
template <typename Predicate>
bool MyStorage<Item>::ForeachMutable(Predicate pre, bool is_handle_first)
{
    Item cache_item = cache_.data.item;
    BitmapIndex hit_index = 0;
    auto checked_cache = false;

    // 缓存处理
    if (cache_.valid) {
        checked_cache = true;
        hit_index = cache_.data.index;
        if (pre(cache_item)) {
            storage_.DifferWrite(cache_.data.index, &cache_.data.item, &cache_item);
            cache_.data.item = cache_item;
            if (is_handle_first) {
                return true;
            }
        }
    }

    // 遍历
    for (auto index = storage_.begin(); index < storage_.end(); index = storage_.next(index)) {
        if (checked_cache && index == hit_index) {
            continue;
        }

        // 遍历对象
        if (ESP_OK != storage_.Read(index, &cache_item)) {
            cache_.valid = false;
            continue;
        } else {
            cache_.valid = true;
            cache_.data.index = index;

            auto tmp = cache_item;
            if (pre(tmp)) {
                storage_.DifferWrite(index, &cache_item, &tmp);
                if (is_handle_first) {
                    return true;
                }
            }
        }
    }

    return false;
}

/// @brief 遍历数据（缓存存在时）
/// @param pre 用户处理函数（返回true表示处理完结）
/// @return 匹配成功时返回true
template <typename Item>
template <typename Predicate>
bool MyStorage<Item>::ForeachReadOnly(Predicate pre, bool is_handle_first)
{
    auto& item = cache_.data.item;
    BitmapIndex hit_index = 0;

    // 缓存处理
    auto checked_cache = false;
    if (cache_.valid) {
        checked_cache = true;
        hit_index = cache_.data.index;
        if (pre(item)) {
            return is_handle_first;
        }
    }

    // 遍历
    for (auto index = storage_.begin(); index < storage_.end(); index = storage_.next(index)) {
        if (checked_cache && hit_index == index) {
            continue;
        }

        // 遍历对象
        if (ESP_OK != storage_.Read(index, &item)) {
            cache_.valid = false;
            continue;
        } else {
            cache_.valid = true;
            cache_.data.index = index;

            if (pre(item)) {
                return is_handle_first;
            }
        }
    }

    return false;
}


/// @brief 在对象不存在时增加对象，存在时修改其内容
/// @param pre 用户定义的判断函数（返回true表示为修改的对象）
template <typename Item>
template <typename Predicate>
bool MyStorage<Item>::Upsert(Predicate pre, const Item& upsert_item)
{
    bool found = false;
    ForeachMutable([&](Item& item) -> bool {
        if (pre(item)) {
            item = upsert_item;
            found = true;
            return true;
        }
        return false;
    }, true);
    if (!found) {
        return Write(upsert_item);
    }
    return true;
}


template <typename Item>
template <typename Predicate>
bool MyStorage<Item>::Read(Predicate pre, Item& output)
{
    auto ret = false;
    ForeachReadOnly([&](const Item& item) -> bool {
        if (pre(item)) {
            output = item;
            ret = true;
            return true;
        }
        return false;
    });

    return ret;
}

/// @brief 根据用户定义的条件删除对象（只删除第1个或全部）
/// @param pre 用户筛选函数，返回true时为选定的删除对象
template <typename Item>
template <typename Predicate>
bool MyStorage<Item>::Del(Predicate pre, bool is_del_first)
{
    Bitmap mask;
    bool found = false;
    Item temp;

    if (cache_.valid && pre(cache_.data.item)) {
        mask |= storage_.IndexToBitmap(cache_.data.index);
        found = true;
        InvalidCacheByIndex(cache_.data.index);
        if (is_del_first) {
            auto err = storage_.Del(mask);
            if (err != ESP_OK) {
                ESP_LOGE(STORAGE_TAG, "Del failed, err=%s", esp_err_to_name(err));
                return false;
            }
            ESP_LOGI(STORAGE_TAG, "Del 1 item by cache");
            return true;
        }
    }

    for (auto index = storage_.begin(); index < storage_.end(); index = storage_.next(index)) {
        if (cache_.valid && index == cache_.data.index) {
            continue;
        }

        if (ESP_OK != storage_.Read(index, &temp)) {
            continue;
        }
        if (pre(temp)) {
            mask |= storage_.IndexToBitmap(index);
            found = true;
            InvalidCacheByIndex(index);
            if (is_del_first) {
                break;
            }
        }
    }

    if (!found) {
        return false;
    }

    auto err = storage_.Del(mask);
    if (err == ESP_OK) {
        ESP_LOGI(STORAGE_TAG, "In this predicate, del %u item",
                 static_cast<unsigned>(mask.Count()));
        InvalidCacheByMask(mask);
        return true;
    }

    ESP_LOGE(STORAGE_TAG, "Del failed, err=%s", esp_err_to_name(err));
    return false;
}

/// @brief 修改符合条件的对象
/// @param pre 用户处理函数，返回true表示选定的对象
template <typename Item>
template <typename Predicate>
bool MyStorage<Item>::Modify(Predicate pre, bool is_handle_first)
{
    return ForeachMutable([&](Item& item) -> bool {
        return pre(item);
    }, is_handle_first);
}


template <typename Item>
template <typename Predicate>
bool MyStorage<Item>::Find(Predicate pre)
{
    bool found = false;

    ForeachReadOnly([&](const Item& item) -> bool{
        if (pre(item)) {
            found = true;
            return true;
        }
        return false;
    });

    return found;
}

/// @brief 清空存储（包括 NVS 位图）
template <typename Item>
bool MyStorage<Item>::Clear()
{
    InvalidAllCache();
    auto err = storage_.Clear();
    return err == ESP_OK;
}
