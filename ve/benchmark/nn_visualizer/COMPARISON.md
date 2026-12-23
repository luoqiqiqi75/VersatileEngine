# Neural Playground 同界面对照报告：VE vs 普通 FastAPI + WS

> 两个项目共享完全相同的神经网络计算引擎 (`mlp.py`, 149 行有效代码) 和完全相同的 HTML/Canvas 渲染 (`frontend/index.html` + `frontend/render.js`, 187 行有效代码)，**像素级同界面**，仅对比数据/指令同步架构差异。

## 1. 一键对比体验

```powershell
# VE 版（端口 12450）
uv run --with fastapi --with uvicorn --with websockets python ve/benchmark/nn_visualizer/backend_ve.py

# 普通 FastAPI + WS 版（端口 12451）
uv run --with fastapi --with uvicorn --with websockets python ve/benchmark/nn_visualizer/backend_plain.py
```

## 2. 胶水与业务代码量对比（扣除共享 MLP 与 Canvas 渲染）

| 模块 | 普通版 (FastAPI + Pydantic + REST + WS) | VE 版 (`ve-py` + `ve-js`) | 对比 |
| --- | ---: | ---: | --- |
| 后端 Python 胶水 | `backend_plain.py`：315 行（有效 **231** 行） | `backend_ve.py`：194 行（有效 **154** 行） | **-33.3%** |
| 前端 JS 胶水 | `app_plain.js`：187 行（有效 **153** 行） | `app_ve.js`：107 行（有效 **87** 行） | **-43.1%** |
| **架构胶水合计** | **384 行有效代码** | **241 行有效代码** | **-37.2%** |
| Pydantic DTO / REST 路由 | 4 个 DTO + 9 个业务路由 + 手写 `WsManager` | **0 个 DTO / 0 个业务路由 / 0 行 WS 广播** | 整层消除 |
| 前端状态 Store / WS 解析 | 手写 `state` + `applySnapshot` + `postJson/putJson` + 5 路 `switch-case` + 手写重连 | **0 Store / 0 fetch / 0 WS 解析**（仅 `ve.connect` + `d()` + `a()` + `cmd.run`） | 整层消除 |
| 运行时调试可观测性 | 需额外写调试接口 | 自带 `/d/*`、`/a/*`、`/cmd/*`、`/ve`、浏览器 `ve.d("net/layers/#2/#3").dump()` | 免费获得 |

## 3. 真实本地跨进程实测性能（25 步 × 3 = 75 Epochs，XOR 收敛 + 动态改架构 `2-8-6-4-1`）

| 实测指标 | 普通版 (FastAPI + WS) | VE 版 (`ve-py` + `ve-js`) | 说明 |
| --- | ---: | ---: | --- |
| 首次连接 + 数据集加载耗时 | `6.9 ms` | `6.4 ms` | 均在毫秒级 |
| 静态数据集体积（3 套 × 120 点） | `7.3 KB` (JSON) | `10.2 KB` (二进制 bin `Asset`) | 点集作为叶子值存进只读 `Asset`，与 `schema("bin")` 统一格式且零响应式开销 |
| 25 步训练总耗时 | `173.7 ms` | `171.8 ms` | 含 25 次指令/请求 + 全网权重/梯度/决策边界同步 |
| 25 步训练推送总流量 | `168.7 KB` (`6.75 KB/步`) | `240.5 KB` (`9.62 KB/步`) | 神经网络每步 100% 权重与决策边界都在变，两者同量级 |
| 动态改架构 `2-8-6-4-1` 流量 | `9.0 KB` | `17.4 KB` | 离线建好子树节点再一次性 `insert`，消除拆零同步开销 |
| 达标反向通知前端 (`>=95%`) | 自定义 `milestone` WS 事件 (OK) | 反向 RPC `cmd.run("ui.milestone")` (OK) | VE 双向统一 Command 模型 |
| FastAPI DeprecationWarning | **0** | **0** | 均使用现代 `lifespan` |

## 4. 原生互转 `toNative()` / `to_native()` 与 C++ 对齐的无损 `dump()`

- 业务快速导出原生对象（JS Object / Array，Py dict / list）：`ve.d("net/layers/#2/#3").toNative()`

```json
{
  "act": 0,
  "bias": 0,
  "grad": 0
}
```

- 无损调试树（严格对齐 C++ `ve::Data::dump()`，保留自身值与匿名键 `#3`）：`ve.d("net/layers/#2/#3").dump()`

```text
#3
  act = 0
  bias = 0
  grad = 0
```

## 5. 客观结论

- **在这类高密度全量变化的场景（每步 95% 权重+热力图都在变）**：VE 的网络吞吐与延迟与手写专用 WS 处于**同一量级**，但仍然砍掉了 **37.2% 的前后端胶水代码**，消灭了全部 Pydantic DTO、9 个 REST 路由、手写 `WsManager`、前端状态同步 `switch-case`；
- **在稀疏更新的大树场景（如前面 5,500 节点设备控制台、每帧更新 50 节点）**：VE 除了同样砍掉 **66% 代码**，还能带来 **24× 带宽优势**与 **0 次无关 React 重渲染 / 0 次 Selector 扫描**。
