#include "my_storage_manager.h"
#include "my_nvs.h"
#include <bit>
#include <cstring>
#include <algorithm>
#include <string.h>

#define TAG "StorageManager"

StorageManager::StorageManager(const std::string& nspace, const std::string& prefix, const StructMeta& meta)
    : nvs_(nspace, NVS_READWRITE)
    , used_(0)
    , space_(CONFIG_MAX_STORAGE)
    , prefix_(prefix)
    , meta_(meta)
{
    Bitmap bm;
    bool found = false;
    const auto err = ReadBitmap(bm, found);
    bool need_format = false;

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Load bitmap failed, err=%s", esp_err_to_name(err));
        need_format = true;
    } else if (!found) {
        need_format = true;                       // 全新设备 / 尚未格式化
    } else {
        bitmap_ = bm;
        if (!CheckMeta(meta_)) {
            need_format = true;                   // 结构体布局变化 / 元信息损坏
        }
    }

    if (need_format) {
        const auto ferr = Format(nspace, prefix_, meta_);
        if (ferr != ESP_OK) {
            ESP_LOGE(TAG, "Format failed, err=%s", esp_err_to_name(ferr));
        }
        // Format 把 NVS 位图写成空，内存状态必须同步清零。
        // 否则 begin()/Read() 会按旧位图去访问已失效的记录。
        bitmap_ = Bitmap{};
        used_ = 0;
        return;
    }

    used_ = bitmap_.Count();
    ESP_LOGI(TAG, "NVS meta check ok, used/space=%u/%u, bitmap words=%u",
             static_cast<unsigned>(used_), static_cast<unsigned>(space_),
             static_cast<unsigned>(Bitmap::kWordCount));
}

/// @brief 读取全部位图 word
/// @note 新布局每个 word 一个 key（前缀 + BITMAP_KEY + 序号）。为了平滑升级，
///       当 word0 的 key 缺失时，回退读取旧的单 word key（前缀 + BITMAP_KEY）。
esp_err_t StorageManager::ReadBitmap(Bitmap& bm, bool& found)
{
    found = false;
    esp_err_t first_err = ESP_OK;

    for (size_t w = 0; w < Bitmap::kWordCount; ++w) {
        const auto key = Key(CONFIG_BITMAP_KEY) + std::to_string(w);
        uint32_t word = 0;
        const auto err = nvs_.read(key, word);
        if (err == ESP_OK) {
            bm.words[w] = word & Bitmap::ValidMask(w);
            found = true;
        } else if (err != ESP_ERR_NVS_NOT_FOUND && first_err == ESP_OK) {
            first_err = err;
        }
    }

    // 兼容旧的单 word 布局：仅在所有新 key 都缺失时回退
    if (!found && first_err == ESP_OK) {
        uint32_t legacy = 0;
        const auto err = nvs_.read(Key(CONFIG_BITMAP_KEY), legacy);
        if (err == ESP_OK) {
            bm.words[0] = legacy & Bitmap::ValidMask(0);
            found = true;
        } else if (err != ESP_ERR_NVS_NOT_FOUND) {
            first_err = err;
        }
    }
    return first_err;
}

esp_err_t StorageManager::WriteBitmap(const Bitmap& bm)
{
    for (size_t w = 0; w < Bitmap::kWordCount; ++w) {
        const auto key = Key(CONFIG_BITMAP_KEY) + std::to_string(w);
        const auto err = nvs_.write(key, bm.words[w]);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

/// @brief 逐项校验 NVS 中的元信息与当前 Item 布局是否一致
/// @return 全部一致返回 true；任何一项读取失败或不一致返回 false（触发 Format）
bool StorageManager::CheckMeta(const StructMeta& meta)
{
    FieldCount count = 0;
    if (nvs_.read(Key(CONFIG_FIELD_COUNT_KEY), count) != ESP_OK || count != meta.count) {
        ESP_LOGW(TAG, "Field count mismatch, reformat.");
        return false;
    }

    FieldSize total = 0;
    if (nvs_.read(Key(CONFIG_TOTAL_BYTES_KEY), total) != ESP_OK || total != meta.total_size) {
        ESP_LOGW(TAG, "Total bytes mismatch, reformat.");
        return false;
    }

    for (FieldCount i = 0; i < meta.count; ++i) {
        const auto idx = std::to_string(i);
        FieldType type = kUnsupport;
        FieldSize bytes = 0;
        size_t offset = 0;

        if (nvs_.read(Key(CONFIG_FIELD_TYPE_KEY) + idx, type) != ESP_OK ||
            type != meta.fields[i].type) {
            ESP_LOGW(TAG, "Field %u type mismatch, reformat.", i);
            return false;
        }
        if (nvs_.read(Key(CONFIG_FIELD_BYTES_KEY) + idx, bytes) != ESP_OK ||
            bytes != meta.fields[i].size) {
            ESP_LOGW(TAG, "Field %u size mismatch, reformat.", i);
            return false;
        }
        if (nvs_.read(Key(CONFIG_FIELD_OFFSET_KEY) + idx, offset) != ESP_OK ||
            offset != meta.fields[i].offset) {
            ESP_LOGW(TAG, "Field %u offset mismatch, reformat.", i);
            return false;
        }
    }
    return true;
}

StorageManager::~StorageManager()
{
    nvs_.commit();
}

/// @brief 位图遍历起点：第一个已占用记录的索引
/// @return 无记录时返回 CONFIG_MAX_STORAGE（与 end() 相等，循环自然结束）
BitmapIndex StorageManager::begin() const
{
    return bitmap_.FirstSet();
}

/// @brief 位图遍历终点：最高已占用索引 + 1
/// @note 空位图时返回 0，与 begin() 相等（CONFIG_MAX_STORAGE 非 0）
BitmapIndex StorageManager::end() const
{
    return bitmap_.End();
}

/// @brief 返回 i 之后的下一个已占用索引
/// @return 没有更多记录时返回 CONFIG_MAX_STORAGE
BitmapIndex StorageManager::next(const BitmapIndex i) const
{
    return bitmap_.NextSet(i);
}


/// @brief 格式化该前缀对应的存储区：写空位图，并写入 Item 的元信息
/// @param nspace  NVS 命名空间
/// @param prefix  键前缀（区分同一命名空间下的不同存储实例）
/// @param meta    由反射生成的 Item 元信息
/// @return ESP_OK 成功；否则为 NVS 写入错误码
esp_err_t StorageManager::Format(const std::string& nspace,
                                        const std::string&prefix,
                                        const StructMeta& meta)
{
    MyNVS nvs(nspace.c_str(), NVS_READWRITE);

    // 位图按 word 逐个写入，每个 word 是 uint32_t。
    // NVS 按 key 校验类型：必须用明确的 uint32_t，若用字面量 0（int，存成 i32），
    // 再读会 ESP_ERR_NVS_TYPE_MISMATCH——这是"全新设备首次初始化"报错的根因。
    std::string key;
    esp_err_t err = ESP_OK;
    for (size_t w = 0; w < Bitmap::kWordCount; ++w) {
        key = prefix + CONFIG_BITMAP_KEY + std::to_string(w);
        err = nvs.write(key, uint32_t(0));
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Format bitmap word %u failed, err=%s",
                     static_cast<unsigned>(w), esp_err_to_name(err));
            return err;
        }
    }

    // 写入元数据：字段数量
    key = prefix + CONFIG_FIELD_COUNT_KEY;
    err = nvs.write(key, meta.count);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Write meta length failed, err=%s", esp_err_to_name(err));
        return err;
    }
    // 写入元数据：总字节数
    key = prefix + CONFIG_TOTAL_BYTES_KEY;
    err = nvs.write(key, meta.total_size);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Write meta bytes failed, err=%s", esp_err_to_name(err));
        return err;
    }

    auto type_pre = prefix + CONFIG_FIELD_TYPE_KEY;
    auto byte_pre = prefix + CONFIG_FIELD_BYTES_KEY;
    auto offset_pre = prefix + CONFIG_FIELD_OFFSET_KEY;
    for (auto i = 0; i < meta.count; i++) {
        // 写入字段类型
        key = type_pre + std::to_string(i);
        err = nvs.write(key, meta.fields[i].type);
        if (ESP_OK != err) {
            ESP_LOGE(TAG, "Write field %d type failed, err=%s", i, esp_err_to_name(err));
            return err;
        }

        // 写入字段字节
        key = byte_pre + std::to_string(i);
        err = nvs.write(key, meta.fields[i].size);
        if (ESP_OK != err) {
            ESP_LOGE(TAG, "Write field %d bytes failed, err=%s", i, esp_err_to_name(err));
            return err;
        }

        // 写入字段偏移
        key = offset_pre + std::to_string(i);
        err = nvs.write(key, meta.fields[i].offset);
        if (ESP_OK != err) {
            ESP_LOGE(TAG, "Write field %d offset failed, err=%s", i, esp_err_to_name(err));
            return err;
        }
    }
    return err;
}

/// @brief 清空所有记录（位图归零），不逐条擦除已写入的 NVS 字段
/// @return ESP_OK 成功；否则为 NVS 写入/提交错误码
esp_err_t StorageManager::Clear()
{
    const auto err = WriteBitmap(Bitmap{});
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Clear bitmap failed, err=%s", esp_err_to_name(err));
        return err;
    }
    // 先写 NVS 成功，再更新内存状态，避免写失败后状态不一致
    bitmap_ = Bitmap{};
    used_ = 0;
    return nvs_.commit();
}

/// @brief 取最低位的空闲槽位索引
/// @return 已满时返回 CONFIG_MAX_STORAGE
BitmapIndex StorageManager::GetFreeIndex()
{
    return bitmap_.FirstClear();
}

/// @brief 按字段类型从 NVS 读取一个字段到 data
/// @param key        完整 NVS key
/// @param field_type 存储类型（决定读取接口与数据类型）
/// @param data       目标字段地址
/// @param bytes      目标容量（仅 kArray_Char / kArray_Blob 使用）
/// @return ESP_OK 成功；否则为 NVS 错误码或 ESP_ERR_INVALID_SIZE
esp_err_t StorageManager::ReadField(const std::string& key, FieldType field_type, void* data, FieldSize bytes)
{
    switch (field_type) {
      case kNormal_1:
        return nvs_.read(key, *static_cast<uint8_t*>(data));
      case kNormal_2:
        return nvs_.read(key, *static_cast<uint16_t*>(data));
      case kNormal_4:
        return nvs_.read(key, *static_cast<uint32_t*>(data));
      case kNormal_8:
        return nvs_.read(key, *static_cast<uint64_t*>(data));
      case kArgStruct:
        {
            auto* arg = reinterpret_cast<ArgStruct*>(data);
            auto err = nvs_.read(key + "L", arg->len);
            if (err == ESP_OK) {
                if (arg->data) {
                    delete[] (char*)(arg->data);
                }
                arg->data = new char[arg->len];
                if (arg->data == nullptr) {
                    ESP_LOGE(TAG, "Cannot allocate memory: %u bytes", arg->len);
                    return ESP_ERR_NO_MEM;
                }
                size_t len = arg->len;
                err = nvs_.read(key + "D", arg->data, &len);
                if (err != ESP_OK) {
                    ESP_LOGE(TAG, "Fail to read data.");
                    return err;
                }
                if (len != arg->len) {
                    ESP_LOGE(TAG, "Data length verify failed.");
                    delete[] (char*)(arg->data);
                    arg->data = nullptr;
                    return ESP_FAIL;
                }
            }
            return err;
        }
      case kString:
        {
            std::string tmp;
            auto err = nvs_.read(key, tmp);
            if (err == ESP_OK) {
                *reinterpret_cast<std::string*>(data) = std::move(tmp);
            }
            return err;
        }
      case kArray_Char:
        {
            // 写入路径用 nvs_set_str，读取必须用字符串读接口，不能走 u8 路径。
            std::string tmp;
            auto err = nvs_.read(key, tmp);
            if (err != ESP_OK) {
                return err;
            }
            if (bytes <= 0) {
                ESP_LOGE(TAG, "kArray_Char: bytes==0，无法确定目标容量");
                return ESP_ERR_INVALID_SIZE;
            }
            size_t cap = static_cast<size_t>(bytes);
            size_t n   = std::min(tmp.size(), cap - 1);
            std::memcpy(data, tmp.data(), n);
            static_cast<char*>(data)[n] = '\0';
            return ESP_OK;
        }
      case kArray_Blob:
        {
            if (bytes == 0) {
            ESP_LOGE(TAG, "Invalid used of this api, bytes=0 when read blob.");
            return ESP_FAIL;
            }
            size_t read_bytes = 0;
            auto err = nvs_.read(key, data, &read_bytes);
            if (read_bytes == bytes) {
                return err;
            }
            ESP_LOGE(TAG, "Read blob bytes not equal given bytes.");
            return ESP_FAIL;
        }
      default:
        ESP_LOGE(TAG, "Unsupported field type.");
        return ESP_ERR_NOT_SUPPORTED;
    }
}

/// @brief 按字段类型把一个字段写入 NVS（无条件写，不做比较）
/// @param key        完整 NVS key
/// @param field_type 存储类型（决定写入接口与数据类型）
/// @param data       源字段地址
/// @param bytes      源容量（仅 kArray_Char / kArray_Blob 使用）
/// @return ESP_OK 成功；否则为 NVS 错误码
esp_err_t StorageManager::WriteField(const std::string& key, FieldType field_type, const void* data, FieldSize bytes)
{
    switch (field_type) {
      case kNormal_1:
        return nvs_.write(key, *static_cast<const uint8_t*>(data));
      case kNormal_2:
        return nvs_.write(key, *static_cast<const uint16_t*>(data));
      case kNormal_4:
        return nvs_.write(key, *static_cast<const uint32_t*>(data));
      case kNormal_8:
        return nvs_.write(key, *static_cast<const uint64_t*>(data));
      case kArgStruct:
        {
            auto* arg = static_cast<const ArgStruct*>(data);
            auto err = nvs_.write(key + "L", arg->len);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Save ArgStruct length failed.");
                return err;
            }
            return nvs_.write(key + "D", arg->data, arg->len);
        }
      case kString:
        return nvs_.write(key, *static_cast<const std::string*>(data));
      case kArray_Char:
        {
            // 与 ReadField 保持对称：统一走 nvs_set_str。
            // strnlen 防止数据没有 '\0' 时越界；bytes 即目标容量。
            const char* s = static_cast<const char*>(data);
            size_t maxlen = bytes > 0 ? static_cast<size_t>(bytes) : std::strlen(s);
            size_t n      = strnlen(s, maxlen);
            return nvs_.write(key, std::string(s, n));
        }
      case kArray_Blob:
        if (bytes <= 0) {
            ESP_LOGE(TAG, "Invalid arg: bytes=%d", bytes);
            return ESP_FAIL;
        }
        return nvs_.write(key, data, bytes);
      default:
        ESP_LOGE(TAG, "Unsupported field type.");
        return ESP_ERR_NOT_SUPPORTED;
    }
}

/// @brief 把一条 Item 按字段写入 NVS，并置位图
/// @param addr Item 首地址
/// @return 成功返回记录索引；失败返回 CONFIG_MAX_STORAGE
BitmapIndex StorageManager::Add(const void* addr)
{
    auto bitmap_index = GetFreeIndex();
    if (bitmap_index == CONFIG_MAX_STORAGE) {
        ESP_LOGE(TAG, "Storage is full (used/space=%u/%u).",
                 static_cast<unsigned>(used_), static_cast<unsigned>(space_));
        return CONFIG_MAX_STORAGE;
    }

    esp_err_t err = ESP_OK;
    std::string pre = prefix_ + std::to_string(bitmap_index) + "-";
    std::string key;
    const uint8_t* offset;

    for(FieldCount field_index = 0; field_index < meta_.count; field_index++) {
        key = pre + std::to_string(field_index);
        offset = static_cast<const uint8_t*>(addr) + meta_.fields[field_index].offset;

        err = WriteField(key, meta_.fields[field_index].type, offset, meta_.fields[field_index].size);
        if (ESP_OK != err) {
            ESP_LOGE(TAG, "Write to NVS failed, key=%s, err=%s", key.c_str(), esp_err_to_name(err));
            return CONFIG_MAX_STORAGE;
        }
    }
    // 先在 NVS 落盘 bitmap，成功后再更新内存状态；
    // 否则写失败时内存已占用该槽位，调用方却收到失败，槽位被永久泄漏。
    Bitmap new_bitmap = bitmap_;
    new_bitmap.Set(bitmap_index);
    err = WriteBitmap(new_bitmap);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Save bitmap failed, err=%s", esp_err_to_name(err));
        return CONFIG_MAX_STORAGE;
    }
    bitmap_ = new_bitmap;
    used_++;
    return bitmap_index;
}

/// @brief 按记录索引逐字段读回一条 Item
/// @param index 记录索引（必须处于占用状态）
/// @param addr  Item 首地址
/// @return ESP_OK 成功；ESP_ERR_INVALID_ARG 索引无效；其它为 NVS 错误码
esp_err_t StorageManager::Read(const BitmapIndex index, void* addr)
{
    if (!bitmap_.Test(index)) {
        ESP_LOGE(TAG, "Invalid index: %d, ignore it.", index);
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = ESP_OK;
    auto pre = prefix_ + std::to_string(index) + "-";
    std::string key;
    uint8_t* offset;

    for(FieldCount field_index = 0; field_index < meta_.count; field_index++) {
        key = pre + std::to_string(field_index);
        offset = reinterpret_cast<uint8_t*>(addr) + meta_.fields[field_index].offset;

        err = ReadField(key, meta_.fields[field_index].type, offset, meta_.fields[field_index].size);
        if (ESP_OK != err) {
            ESP_LOGE(TAG, "Read field %d failed, err=%s", field_index, esp_err_to_name(err));
            return err;
        }
    }
    return err;
}

/// @brief 删除一条记录（仅清除位图，不擦除已写入的 NVS 字段）
/// @param index 记录索引（必须处于占用状态）
/// @return ESP_OK 成功；ESP_ERR_INVALID_ARG 索引无效；其它为 NVS 错误码
esp_err_t StorageManager::Del(const BitmapIndex index)
{
    if (!IsValidIndex(index)) {
        ESP_LOGE(TAG, "Invalid index: %d, ignore it.", index);
        return ESP_ERR_INVALID_ARG;
    }
    if (!bitmap_.Test(index)) {
        ESP_LOGE(TAG, "Index %d is not in use.", index);
        return ESP_ERR_INVALID_ARG;
    }

    auto new_bitmap = bitmap_;
    new_bitmap.Reset(index);
    const auto err = WriteBitmap(new_bitmap);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Del failed to save bitmap, err=%s", esp_err_to_name(err));
        return err;
    }
    bitmap_ = new_bitmap;
    used_--;
    return err;
}

/// @brief 按位图掩码批量删除记录；mask 中未占用的位会被忽略
esp_err_t StorageManager::Del(const Bitmap& mask)
{
    // 只统计实际在用的位，避免 mask 含未使用位时把 used_ 减成负数
    const auto effective = bitmap_ & mask;
    const auto count = effective.Count();
    if (count == 0) {
        ESP_LOGE(TAG, "Del nothing in use.");
        return ESP_ERR_INVALID_ARG;
    }

    const auto new_bitmap = bitmap_ - effective;
    const auto err = WriteBitmap(new_bitmap);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Del failed to save bitmap, err=%s", esp_err_to_name(err));
        return err;
    }
    bitmap_ = new_bitmap;
    used_ -= count;
    return err;
}

/// @brief 按字段逐项比较新旧数据，只把变化的字段写回 NVS
/// @param bitmap_index 记录索引
/// @param old_ptr      旧数据地址
/// @param new_ptr      新数据地址
/// @return ESP_OK 成功；遇到首个写入错误时返回该错误码
esp_err_t StorageManager::DifferWrite(BitmapIndex bitmap_index, const void* old_ptr, const void* new_ptr)
{
    if (!bitmap_.Test(bitmap_index)) {
        ESP_LOGE(TAG, "Invalid index: %d, ignore it.", bitmap_index);
        return ESP_ERR_INVALID_ARG;
    }

    std::string key;
    const uint8_t* odptr;
    const uint8_t* ndptr;
    esp_err_t err = ESP_OK;

    for (auto field_index = 0; field_index < meta_.count; field_index++) {
        odptr = static_cast<const uint8_t*>(old_ptr) + meta_.fields[field_index].offset;
        ndptr = static_cast<const uint8_t*>(new_ptr) + meta_.fields[field_index].offset;
        key = prefix_ + std::to_string(bitmap_index) + "-" + std::to_string(field_index);

        switch (meta_.fields[field_index].type) {
          case kNormal_1:
            if (*ndptr != *odptr) {
                err = nvs_.write(key, *ndptr);
            }
            break;
          case kNormal_2:
            if (*reinterpret_cast<const uint16_t*>(ndptr) != *reinterpret_cast<const uint16_t*>(odptr)) {
                err = nvs_.write(key, *reinterpret_cast<const uint16_t*>(ndptr));
            }
            break;
          case kNormal_4:
            if (*reinterpret_cast<const uint32_t*>(ndptr) != *reinterpret_cast<const uint32_t*>(odptr)) {
                err = nvs_.write(key, *reinterpret_cast<const uint32_t*>(ndptr));
            }
            break;
          case kNormal_8:
            if (*reinterpret_cast<const uint64_t*>(ndptr) != *reinterpret_cast<const uint64_t*>(odptr)) {
                err = nvs_.write(key, *reinterpret_cast<const uint64_t*>(ndptr));
            }
            break;
          case kArgStruct:
            {
                auto* narg = reinterpret_cast<const ArgStruct*>(ndptr);
                auto* oarg = reinterpret_cast<const ArgStruct*>(odptr);
                if (narg->len != oarg->len) {
                    err = nvs_.write(key + "L", narg->len);
                    if (err == ESP_OK) {
                        err = nvs_.write(key + "D", narg->data, narg->len);
                    }
                } else if (0 != memcmp(narg->data, oarg->data, narg->len)) {
                    // 长度相同但内容不同
                    err = nvs_.write(key + "D", narg->data, narg->len);
                }
            }
            break;
          case kString:
            {
                const std::string& new_str = *reinterpret_cast<const std::string*>(ndptr);
                const std::string& old_str = *reinterpret_cast<const std::string*>(odptr);
                if ( new_str != old_str) {
                    err = nvs_.write(key, *reinterpret_cast<const std::string*>(ndptr));
                }
            }
            break;
          case kArray_Char:
            {
                auto bytes = meta_.fields[field_index].size;
                const char* ns = reinterpret_cast<const char*>(ndptr);
                const char* os = reinterpret_cast<const char*>(odptr);
                if (strncmp(ns, os, bytes) != 0) {
                    size_t n = strnlen(ns, bytes);
                    err = nvs_.write(key, std::string(ns, n));
                }
            }
            break;
          case kArray_Blob:
            {
                auto bytes = meta_.fields[field_index].size;
                if (0 != memcmp(ndptr, odptr, bytes)) {
                    err = nvs_.write(key, static_cast<const void*>(ndptr), bytes);
                }
            }
            break;
          default:
            ESP_LOGE(TAG, "Unsupported field type: %d.",
                     static_cast<int>(meta_.fields[field_index].type));
            return ESP_ERR_NOT_SUPPORTED;
        }
        if (ESP_OK != err) {
            ESP_LOGE(TAG, "Differ write failed, field index=%d.", field_index);
            break;
        }
    }

    return err;
}