# Relic Services 设计与规则规范

Relic Services 是 CantoMk.6 的系统内置服务（`src/services/relic/`），负责：

1. **记录**：按「时间/App、频率」三个维度记录设备使用习惯
   - 频率维度覆盖：**星期几**、**小时时段**、**分钟时段**（1 分钟精度）
   - 类型区分：**使用 App** 与 **深睡唤醒仅看时间（BlockOnly）**
2. **执行**：读取外部 LLM 生成的细粒度规则，动态调整：
   - **App 排序**（直接改写 `app_order` 配置，用户不手动排序）
   - **L2 自动待机阈值**（熄屏累计无触摸多久进入深睡）
   - **BlockOnly 触屏轮询周期**（深睡时轮询触摸的 fast/slow 周期）

> 手表侧只做记录与规则匹配，**不部署机器学习**；规律学习由 PC 上的 LLM 完成。

---

## 1. 数据文件

| 文件 | 方向 | 说明 |
|---|---|---|
| `/sdcard/history/relic/usage.json` | 手表写、LLM 读 | 使用习惯记录（三维度 + 唤醒事件） |
| `/sdcard/relic/extern.json` | LLM 写、手表读 | 规则文件（只在完整系统启动时加载） |

### 1.1 执行时机（重要）

- **BlockOnly 阶段**（深睡轮询触摸 → 极简时钟，不加载完整系统）：
  - 无法写 SD，唤醒事件写入 **RTC 内存环形缓冲**（最多 32 条）。
  - 使用上一次完整系统启动时写入 RTC 的 blockonly 轮询参数。
- **完整系统启动时**（`cos_init()` → `cos_service_relic_init()`）：
  1. 排空 RTC 唤醒事件并合并进 `usage.json`（立即落盘）；
  2. 读取 `/sdcard/relic/extern.json`；
  3. 按当前时间/唤醒类型/使用统计评估规则，应用：
     - App 排序 → 改写 `app_order` 配置；
     - L2 阈值 → `cos_pm_set_l2_idle_ms()`（省电模式激活时跳过，省电策略优先）；
     - blockonly 轮询参数 → 写入 RTC 内存，供后续深睡轮询直接使用。
- **运行期不重新加载规则**（`relic reload` 仅用于调试）。

### 1.2 `usage.json` 结构

```json
{
  "version": 1,
  "updated": "2026-12-31T10:05:00",
  "totals": {
    "launches": 120,
    "seconds": 3600,
    "dow": [0, 20, 18, 19, 21, 15, 8],
    "hour": [0, 0, 0, 0, 0, 0, 1, 3, 8, 12, 15, 9, 6, 4, 10, 8, 7, 6, 5, 4, 3, 2, 1, 0],
    "minute": { "405": 2, "410": 5, "615": 1 }
  },
  "wake": {
    "glance": 30,
    "app": 12,
    "dow": [1, 4, 3, 5, 6, 5, 2],
    "hour": [0, 0, 0, 0, 0, 0, 3, 5, 2, 1, 1, 0, 0, 0, 2, 1, 1, 0, 0, 0, 0, 0, 0, 0],
    "minute": { "417": 3, "420": 1 }
  },
  "apps": {
    "com.cantomk6.alarm": {
      "launches": 25,
      "seconds": 1200,
      "dow": [0, 4, 3, 4, 5, 3, 1],
      "hour": [0, 0, 0, 0, 0, 0, 1, 8, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0],
      "minute": { "417": 2, "420": 3 },
      "wake_app": 4
    }
  },
  "wake_events": [
    { "ts": "2026-12-31T07:15", "dow": 4, "kind": "glance" }
  ]
}
```

字段说明：

- `totals`：App 启动统计（每次 `cos_app_launch_immediately` 计一次）
  - `launches` / `seconds`：总启动次数 / App 前台总秒数
  - `dow[0..6]`：**0=周日 … 6=周六**
  - `hour[0..23]`：小时分布
  - `minute`：稀疏对象，key 为**当天第几分钟** `0..1439`（`hour*60+min`）
- `wake`：深睡唤醒事件统计（BlockOnly 仅看时间 + 唤醒后使用 App）
  - `glance`：极简时钟显示后未进完整系统（仅看时间）
  - `app`：极简时钟 5 击进入完整系统（使用 App）
  - `dow` / `hour` / `minute`：唤醒触发时间节点分布（两种类型合计）
- `apps`：每个 App 的同类统计（`wake_app` 为唤醒后首次启动归因）
- `wake_events`：最近最多 32 条唤醒事件（按时间先后）
  - `kind`：`"glance"` / `"app"` / `"manual"`
- 计数为 `uint16` 饱和累加（最大 65535）

---

## 2. `extern.json` 规则语法规范

顶层结构：

```json
{
  "version": 1,
  "class_periods": [
    { "start": "06:50", "end": "07:20" },
    { "start": "07:50", "end": "08:40" }
  ],
  "rules": [
    {
      "id": "rule_name",
      "enabled": true,
      "priority": 100,
      "when": { ... },
      "then": { ... }
    }
  ]
}
```

- `class_periods`（可选）：覆盖内置上课时段表，**0-based 索引**供 `class_rel` 引用。
  省略时使用内置默认表（见下）。
- `rules`（必填数组）：最多 32 条。单条规则解析失败会被跳过并记录警告，不影响其它规则。
- `version`：保留字段，当前为 1。

### 2.1 内置默认上课时段（`class` 索引 0..11）

| 索引 | 时段 | 索引 | 时段 |
|---|---|---|---|
| 0 | 06:50–07:20 | 6 | 15:00–15:40 |
| 1 | 07:50–08:40 | 7 | 15:50–16:30 |
| 2 | 09:20–10:00 | 8 | 16:40–17:20 |
| 3 | 10:10–10:50 | 9 | 18:30–19:55 |
| 4 | 11:00–11:50 | 10 | 20:10–21:00 |
| 5 | 14:00–14:50 | 11 | 21:10–22:00 |

### 2.2 规则字段

| 字段 | 类型 | 说明 |
|---|---|---|
| `id` | string | 规则标识（日志用） |
| `enabled` | bool | 默认 `true` |
| `priority` | int | 越大越优先；同优先级按文件顺序 |
| `when` | object | 条件组，**各条件之间为 AND**；省略/空对象 = 恒真 |
| `then` | object | 动作组，可组合多个动作 |

### 2.3 `when` 条件（全部可选）

> 所有时间条件以**完整系统启动时刻**（评估规则时）的本地时间为准。

#### `dow` — 星期几
```json
"dow": [0, 6]
```
- 取值 `0..6`（**0=周日**，6=周六）；数组内为 OR。

#### `hour` — 小时时段
```json
"hour": [ { "from": 0, "to": 6 } ]
```
- `from` 取值 `0..23`，`to` 取值 `0..24`；
- 区间语义为**半开区间** `[from, to)`；`from > to` 时跨零点环绕；
- 数组内多个区间为 OR；最多 4 个区间。

#### `minute` — 分钟时段（绝对时间）
```json
"minute": [ { "from": "10:05", "to": "10:10" } ]
```
- 格式 `"HH:MM"`，语义为**半开区间** `[from, to)`；`from > to` 跨零点环绕；
- 数组内 OR；最多 4 个区间。

#### `class_rel` — 相对上课时段（分钟级细粒度）
```json
"class_rel": [ { "class": 3, "anchor": "end", "from": -5, "to": 0 } ]
```
- `class`：`class_periods` 的 0-based 索引；
- `anchor`：`"start"`（上课开始）或 `"end"`（下课结束），默认 `"end"`；
- `from` / `to`：相对锚点的分钟偏移，**闭区间** `[anchor+from, anchor+to]`；
  - 例：`{"class": 3, "anchor": "end", "from": -5, "to": 0}` = 第 3 节下课前 5 分钟到下课；
- 数组内 OR；最多 4 个区间。

#### `wake` — 本次启动的唤醒类型
```json
"wake": ["glance", "app"]
```
- `"manual"`：普通开机/手动唤醒
- `"glance"`：深睡唤醒仅看时间
- `"app"`：深睡唤醒后进入完整系统使用 App（极简时钟 5 击）
- 数组内 OR。

#### `app` — 最近一次启动的 App
```json
"app": ["com.cantomk6.alarm", "com.cantomk6.calendar"]
```
- 字符串或字符串数组；匹配 `cos_app_list_get_last_launch_app_id()`；最多 4 项。

#### `freq` — 基于 `usage.json` 的频率条件
```json
"freq": {
  "scope": "hour",
  "bucket": 10,
  "metric": "ratio",
  "op": "<=",
  "value": 0.05,
  "app": "com.cantomk6.alarm"
}
```
| 字段 | 取值 | 说明 |
|---|---|---|
| `scope` | `"dow"` / `"hour"` / `"minute"` | 统计维度 |
| `bucket` | int 或 `"HH:MM"` | 桶：dow `0..6`、hour `0..23`、minute `0..1439`（`"HH:MM"` 仅 minute） |
| `metric` | `"count"`（默认）/ `"ratio"` | 计数 / 占该维度总次数的比例 |
| `op` | `"<="` `">="` `"<"` `">"` `"=="` | 比较符 |
| `value` | number | 比较值 |
| `app` | string（可选） | 指定 App 的统计；省略则用 `totals` |

- 频率数据来源为当前 `usage.json`（完整启动时已合并 RTC 事件）。

### 2.4 `then` 动作

#### `app_order` — 改写 App 排序
```json
"app_order": {
  "order": ["com.cantomk6.calendar", "com.cantomk6.dictionary"],
  "pin_top": ["com.cantomk6.alarm"],
  "boost": { "com.cantomk6.notepad": 10 }
}
```
- `order`（别名 `pin_top`）：把列出的 App 按顺序移到最前（不存在的 id 忽略，自动去重）；
- `boost`：给 App 加权重（整数，可负）；未被 `order` 置顶的 App 按 boost 降序排列（同分保持原顺序）；
- 多条命中规则按 `priority` 降序累加：`order` 依次追加去重，`boost` 相加；
- 结果写入 `app_order` 配置（与当前顺序相同则不写）。

#### `l2_idle_ms` — L2 自动待机阈值（毫秒）
```json
"l2_idle_ms": 300000
```
- 熄屏累计无触摸多久进入 L2 深睡；钳制范围 `60000..14400000`（1 分钟 ~ 4 小时）；
- 省电模式激活时**跳过**（省电策略优先）；仅在完整启动时应用。

#### `blockonly` — BlockOnly 触屏轮询周期
```json
"blockonly": {
  "fast_ms": 8000,
  "slow_ms": 16000,
  "slow_after_wakes": 20
}
```
- `fast_ms`：前 `slow_after_wakes` 次唤醒使用的轮询周期（ms），钳制 `1000..60000`；
- `slow_ms`：之后使用的降频周期（ms），钳制 `1000..120000`；
- `slow_after_wakes`：降频阈值（次），钳制 `1..1000`；
- 未指定字段使用板级默认值（当前 8000 / 16000 / 20）。

### 2.5 冲突与默认值

- 标量动作（`l2_idle_ms`、`blockonly.*`）：按 `priority` 降序，**首个命中规则**的字段生效（逐字段合并）。
- `app_order`：所有命中规则按 `priority` 降序累加。
- 无 `extern.json`、解析失败或规则被跳过：全部回退默认值，不影响系统启动。
- 无命中规则：`l2_idle_ms` 保持系统默认（15 分钟），blockonly 参数回退默认（8s/16s/20 次）。

---

## 3. 给 LLM 的生成建议

1. 先读取 `/sdcard/history/relic/usage.json`，统计：
   - `totals.dow/hour/minute`：App 使用频率分布（可计算 `ratio = bucket / sum`）；
   - `wake.dow/hour/minute`：深睡唤醒触发时间节点（`glance` vs `app`）；
   - `apps.<id>.*`：单个 App 的使用时段偏好。
2. 用**具体时间/频率阈值**表达规律，避免模糊描述；分钟级场景优先用 `class_rel`。
3. 规则尽量小而正交：每条规则只调一个目标（排序 / L2 / blockonly），用 `priority` 控制覆盖。
4. 数值必须落在钳制范围内；无法确定的字段直接省略（继承默认）。
5. 输出**严格 JSON**（无注释、无尾逗号），且每条规则的 `then` 至少包含一个有效动作。

### 示例 `extern.json`

```json
{
  "version": 1,
  "rules": [
    {
      "id": "late-night-sleep-soon",
      "priority": 100,
      "when": { "hour": [{ "from": 0, "to": 6 }] },
      "then": {
        "l2_idle_ms": 300000,
        "blockonly": { "fast_ms": 16000, "slow_ms": 32000, "slow_after_wakes": 10 }
      }
    },
    {
      "id": "weekend-lighter-use",
      "priority": 90,
      "when": { "dow": [0, 6] },
      "then": {
        "l2_idle_ms": 900000,
        "blockonly": { "fast_ms": 12000, "slow_ms": 24000 }
      }
    },
    {
      "id": "class-in-session-standby",
      "priority": 80,
      "when": {
        "dow": [1, 2, 3, 4, 5],
        "class_rel": [
          { "class": 0, "anchor": "start", "from": 0, "to": 25 },
          { "class": 1, "anchor": "start", "from": 0, "to": 45 }
        ]
      },
      "then": {
        "l2_idle_ms": 180000,
        "blockonly": { "fast_ms": 12000, "slow_ms": 24000 }
      }
    },
    {
      "id": "near-class-end-glance",
      "priority": 110,
      "when": {
        "dow": [1, 2, 3, 4, 5],
        "class_rel": [
          { "class": 0, "anchor": "end", "from": -5, "to": 0 },
          { "class": 1, "anchor": "end", "from": -5, "to": 0 },
          { "class": 2, "anchor": "end", "from": -5, "to": 0 },
          { "class": 3, "anchor": "end", "from": -5, "to": 0 }
        ]
      },
      "then": {
        "blockonly": { "fast_ms": 4000, "slow_ms": 8000, "slow_after_wakes": 40 },
        "app_order": { "order": ["com.cantomk6.alarm"] }
      }
    },
    {
      "id": "morning-study-order",
      "priority": 70,
      "when": {
        "dow": [1, 2, 3, 4, 5],
        "hour": [{ "from": 6, "to": 7 }],
        "freq": { "scope": "hour", "bucket": 6, "metric": "ratio", "op": ">=", "value": 0.1 }
      },
      "then": {
        "app_order": {
          "order": ["com.cantomk6.calendar", "com.cantomk6.dictionary"],
          "boost": { "com.cantomk6.notepad": 5 }
        },
        "l2_idle_ms": 900000
      }
    }
  ]
}
```

> 示例中的 App id 仅作演示，实际请使用设备上已安装 App 的真实 id（见 `app_order` / `usage.json` 的 `apps` 键）。

---

## 4. 调试命令（Shell）

| 命令 | 说明 |
|---|---|
| `relic status` | 显示规则加载状态、usage 摘要、已应用的 L2/blockonly 参数 |
| `relic reload` | 重新读取 `extern.json` 并应用（调试用；正常运行仅启动时加载） |
| `relic save` | 立即把脏 usage 数据落盘 |
| `relic reset` | 清空使用记录（内存 + SD） |

---

## 5. 限制与注意事项

- 规则仅在**完整系统启动**时加载/应用；blockonly 唤醒不会重读规则。
- BlockOnly 阶段不写 SD：唤醒事件先入 RTC 环形缓冲（32 条，满则覆盖最旧），
  在下次完整启动时合并进 `usage.json`。
- `usage.json` 采用流式写入，仅在 App 退出/熄屏/定时（30s）/深睡前等时机落盘，
  避免 SD 写放大。
- `l2_idle_ms` 与 blockonly 参数会被钳制到安全范围；省电模式激活时 L2 阈值由省电策略接管。
- 修改 `extern.json` 后需重启（或 `relic reload`）才会生效。
