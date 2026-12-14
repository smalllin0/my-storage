# MyStorage 组件

基于 NVS 的结构化数据存储：**一个 `MyStorage<Item>` 管理多条同类型记录**，支持增删改查和按字段差量写回。

字段元数据不再手写——由 [`espp/reflect_cpp`](https://components.espressif.com/components/espp/reflect_cpp) 在编译期从 `Item` 结构体反射生成（字段名、类型、大小、偏移），用户结构体**不需要任何宏**。

## 使用要求

1. `Item` 必须是**可默认构造的 aggregate**（普通 struct，无用户构造函数、无 private 成员）；
2. 字段类型须为组件支持的 NVS 类型（见下表），否则编译期 `static_assert` 报错；
3. 适当给予较大的 NVS 分区（记录数上限见 `CONFIG_MAX_STORAGE`）；
4. 使用非标准布局时，需在相应 CMakeLists 设置 `-Wno-invalid-offsetof`（反射用地址差算偏移，不走 `offsetof`，一般不需要）；
5. 依赖 C++23+（reflect_cpp 要求；IDF 6.1 工具链默认 gnu++26 满足）。

## 支持的字段类型

| C++ 类型 | FieldType | NVS 写入方式 |
|---|---|---|
| 1/2/4/8 字节整数、bool、枚举、浮点 | `kNormal_1/2/4/8` | 按字长原样写 |
| `std::string` | `kString` | `nvs_set_str` |
| `char[N]` | `kArray_Char` | `nvs_set_str`（按容量截断 + `'\0'`） |
| 其它数组 `T[N]` | `kArray_Blob` | blob |
| `ArgStruct`（32 位） | `kArgStruct` | 长度 + blob |

指针请用 `ArgStruct`（需自带长度）。字段数量上限 65535（实际受 NVS 分区和 key 长度约束）。

## 快速上手

```cpp
#include "my_storage.h"

// 1. 定义结构体：无任何宏
struct WifiAuth {
    char     ssid[33];
    char     passwd[65];
    uint32_t channel{1};
};

// 2. 构造：只需一个键前缀（同一命名空间下区分不同结构体）
MyStorage<WifiAuth> storage("Wifi");

// 3. 写入（无条件追加一条）
WifiAuth auth{"home", "secret", 6};
storage.Write(auth);

// 4. 读取 / 查找
WifiAuth out{};
storage.Read([](const WifiAuth& a) { return a.channel == 6; }, out);
bool exists = storage.Find([](const WifiAuth& a) { return std::string(a.ssid) == "home"; });

// 5. 有条件更新（存在即改，不存在则追加）
storage.Upsert([](const WifiAuth& a) { return std::string(a.ssid) == "home"; }, auth);

// 6. 遍历修改（返回 true 表示字段被改写，组件自动做差量写回）
storage.ForeachMutable([](WifiAuth& a) {
    if (a.channel == 0) { a.channel = 1; return true; }
    return false;
});

// 7. 删除 / 清空 / 落盘
storage.Del([](const WifiAuth& a) { return a.channel == 6; });
storage.Clear();
storage.Commit();
```

`ForeachReadOnly` / `Modify` 与上面同构；谓词签名分别为 `bool(const Item&)` 和 `bool(Item&)`。

## API

| 方法 | 说明 |
|---|---|
| `Write(item)` | 无条件追加一条 |
| `Upsert(pre, item)` | 命中谓词则整条替换，否则追加 |
| `Read(pre, out)` | 首条命中拷入 `out` |
| `Find(pre)` | 是否存在命中项 |
| `ForeachReadOnly(pre, first=true)` | 只读遍历 |
| `ForeachMutable(pre, first=true)` | 可改遍历；返回 true 的项差量写回 |
| `Modify(pre, first=true)` | `ForeachMutable` 的简写 |
| `Del(pre, first=true)` | 删除命中项（首条或全部） |
| `Clear()` | 清空所有记录 |
| `Commit()` | 立即落盘（析构也会 commit） |
| `GetSize() / GetUsed()` | 容量 / 已用记录数 |
| `SetPrintf(fn)` | 设置用户打印回调 |

`first=true` 表示只处理第一条命中项；`first=false` 处理全部。

## 元数据是怎么来的

`MyStorage<Item>` 构造时调用 `my_storage::MakeMeta<Item>()`：

1. 默认构造一个临时 `Item`；
2. `rfl::to_view(dummy)` 生成字段指针视图；
3. `view.apply` 逐个字段：
   - `f.name()` → 字段名（`std::string_view`，编译期字面量）
   - `decltype(*f.value())` → 字段类型 → `FieldType` / `sizeof`
   - `f.value()` 与 `&dummy` 的地址差 → 字段偏移
4. 结果缓存在 `static` 局部，进程内每个 `Item` 类型只算一次。

字段名写入元信息（用于校验与后续扩展），**不进 NVS key**；NVS key 仍按「前缀 + 记录索引 + 字段序号」组织，因此与旧版本数据布局兼容。

> 元数据**只**由反射自动生成：手写元数据的 `DECLARE_META` / `FIELD` 宏、以及手动传元信息的 `MyStorage(prefix, meta)` 双参数构造均已移除。构造 storage 只需 `MyStorage<Item>(prefix)`。

## NVS 布局

- 命名空间：`"storage"`（`CONFIG_NAMESPACE`）
- 位图：`prefix + "-bm" + <word>`，每个 word 为 `uint32`，一位一条记录；
  共 `ceil(CONFIG_MAX_STORAGE / 32)` 个 key。例如 65 条记录占 3 个 word。
  升级自单 word 旧版本时，若 word0 的 key 缺失会回退读取旧的 `prefix + "-bm"`，已有记录不丢失。
- 元信息：字段数 / 总字节数 / 每字段类型 / 字节数 / 偏移（后缀见 Kconfig）
- 记录数据：`prefix + "<index>-<field>"`

构造时校验元信息，若结构体定义变化（字段数、类型、大小、偏移任一不符）会自动 `Format` 重建——**改结构体后旧数据不保留**。
调整 `CONFIG_MAX_STORAGE` 不会让已有记录失效：新增的 word 按 0 读取。

## 配置（Kconfig）

| 配置 | 默认 | 范围 | 说明 |
|---|---|---|---|
| `CONFIG_MAX_STORAGE` | 32 | 1–256 | 记录数上限；位图为数组，可突破 32 |
| `CONFIG_BITMAP_KEY` 等 | 见 Kconfig | — | 各元信息 key 的后缀 |

## 源码结构

全部位于 `src/`：

| 文件 | 职责 |
|---|---|
| `my_storage_meta.h` | 反射元数据类型与 `MakeMeta<Item>()` 工厂 |
| `my_storage_bitmap.h` | 数组位图 `Bitmap` 的位运算与遍历（header-only） |
| `my_storage_manager.h/.cpp` | NVS 序列化、元信息校验、字段读写与差量写 |

公开头 `include/my_storage.h` 只需包含 `my_storage_manager.h`，内部头通过相对路径带入。

## 依赖

- `my-nvs`：NVS 读写封装
- `espp/reflect_cpp`（>=1.4.8）：header-only 反射核心，编译期生成字段元数据

## 版本

- 2.1.0 — 位图改为数组，`CONFIG_MAX_STORAGE` 可配置（1–256，默认 32），源码按职责拆分到 `src/`。
- 2.0.0 — 元数据由手写宏改为 reflect_cpp 反射自动生成。
