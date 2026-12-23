/**
 * Real, runnable side-by-side code comparisons (Plain vs VE) for all 6 pages:
 *   Data:    data-js | data-py | data-mix
 *   Command: cmd-js  | cmd-py  | cmd-mix
 *
 * Line counts (effective LOC) are computed directly from the displayed code —
 * zero hand-waved numbers, every line is inspectable side by side.
 */

export const CODE_COMPARISONS = {
  "data-js": {
    tabs: [
      {
        id: "crud",
        label: "真实业务：多层状态修改 & Props 透传",
        plainTitle: "普通 React / Zustand 真实业务写法（AI 常见）",
        veTitle: "VE JS 真实业务写法（零 Manager / 零透传）",
        plainCode: `// 全局 Store + 手写 4 层嵌套不可变更新（改一个温度穿 4 层）
const useStationStore = create((set, get) => ({
  stations: {},
  alarms: [],
  updateJointTemp(stId, armId, jointId, temp) {
    const st = get().stations[stId];
    const arm = st?.arms?.[armId];
    if (!arm?.joints?.[jointId]) return;
    set((s) => ({
      stations: {
        ...s.stations,
        [stId]: {
          ...s.stations[stId],
          arms: {
            ...s.stations[stId].arms,
            [armId]: {
              ...s.stations[stId].arms[armId],
              joints: {
                ...s.stations[stId].arms[armId].joints,
                [jointId]: { ...arm.joints[jointId], temp },
              },
            },
          },
        },
      },
      // 跨模块联动：还得手动同步维护告警列表，漏改就不同步
      alarms: temp > 70
        ? [...s.alarms, \`\${stId}/\${armId}/\${jointId}:\${temp}\`]
        : s.alarms,
    }));
  },
  removeArm(stId, armId) {
    const { [armId]: _, ...rest } = get().stations[stId]?.arms ?? {};
    set((s) => ({
      stations: { ...s.stations, [stId]: { ...s.stations[stId], arms: rest } },
    }));
  },
}));

// 组件层还得一层层透传 ID：StationPage -> ArmPanel -> JointCard
function ArmPanel({ stId, armId }) {
  const arm = useStationStore((s) => s.stations[stId]?.arms?.[armId]);
  if (!arm) return null;
  return Object.keys(arm.joints).map((jid) => (
    <JointCard key={jid} stId={stId} armId={armId} jointId={jid} />
  ));
}`,
        veCode: `import { d } from "ve";
import { useAsset, useChildren, useData } from "ve/react";

// 业务写入：无需 Store / 无需 4 层 {...} 拷贝，路径直达
d("stations/lineA/arm1/j3/temp").update(74.2);

// 删除整条机械臂：一行自动解绑并触发 onRemoved + 祖先冒泡
d("stations/lineA").remove("arm1");

// React 组件：零 Props 透传，useChildren 只响应增删、useData 只响应单叶
function ArmPanel({ path }) {
  const joints = useChildren(\`\${path}/joints\`); // 温度刷新不会重绘本列表！
  return joints.map(({ key }) => <JointCard key={key} path={\`\${path}/joints/\${key}\`} />);
}
function JointCard({ path }) {
  const temp = useData(\`\${path}/temp\`, 0);        // 仅该关节温度变化时重绘
  const limit = useAsset(\`limits/\${path}\`, 70);   // 只读配置直读，零订阅开销
  return <div className={temp > limit ? "hot" : ""}>{temp.toFixed(1)} °C</div>;
}`,
      },
      {
        id: "events",
        label: "真实业务：跨模块告警 & 信号满天飞",
        plainTitle: "普通 JS 多 Manager + EventBus + useEffect 联动",
        veTitle: "VE JS 一处 watch 冒泡统一收口",
        plainCode: `// AI 常见写法：全局 DeviceManager + AlarmManager + EventBus 互相拉扯
class DeviceManager {
  constructor(bus) {
    this.bus = bus;
    this.tree = new Map();
  }
  setTemp(stId, armId, jointId, temp) {
    const joint = this.tree.get(stId)?.get(armId)?.get(jointId);
    if (!joint || joint.temp === temp) return;
    joint.temp = temp;
    // 必须记得手动发信号，另一处代码直接改 joint.temp 就会漏通知！
    this.bus.emit("joint:temp", { stId, armId, jointId, temp });
  }
  removeArm(stId, armId) {
    this.tree.get(stId)?.delete(armId);
    this.bus.emit("arm:removed", { stId, armId });
  }
}

class AlarmManager {
  constructor(bus) {
    this.active = new Map();
    bus.on("joint:temp", ({ stId, armId, jointId, temp }) => {
      const key = \`\${stId}/\${armId}/\${jointId}\`;
      if (temp > 70) this.active.set(key, temp);
      else this.active.delete(key);
    });
    // 删掉机械臂时还要单独监听清理，否则残留僵尸告警
    bus.on("arm:removed", ({ stId, armId }) => {
      for (const k of [...this.active.keys()]) {
        if (k.startsWith(\`\${stId}/\${armId}/\`)) this.active.delete(k);
      }
    });
  }
}`,
        veCode: `import { d } from "ve";

// 无需 DeviceManager / EventBus：限定深度 watchAll(true, 4) 沿监听链冒泡
d("stations").watchAll(true, 4);

const unsubAlarm = d("stations").onActivated((ev) => {
  const path = ev.source.path();
  // 任何深层节点改值、新增、删除都会沿树冒泡到这一处
  if (ev.op === "set" && path.endsWith("/temp")) {
    if (ev.value > 70) d(\`alarms/\${path}\`).set(ev.value);
    else d("alarms").erase(path);
  } else if (ev.op === "remove") {
    d("alarms").erase(path); // 删臂自动连带清掉子树告警
  }
});`,
      },
      {
        id: "html",
        label: "特色能力：HTML / XML 重名顺序节点",
        plainTitle: "普通 JS JSON/Object 模拟 HTML（必须套 {tag, text, children}）",
        veTitle: "VE Data 原生支持同名顺序节点 + 值与子节点共存",
        plainCode: `// JS Object 不允许同名 key（两个 <li> 会互相覆盖），只能硬套数组包装对象
const doc = {
  tag: "body",
  children: [
    { tag: "h1", text: "产线监控" },
    {
      tag: "ul",
      children: [
        { tag: "li", text: "工位 A" },
        { tag: "li", text: "工位 B" },
        { tag: "li", text: "工位 C" },
      ],
    },
    { tag: "p", text: "状态: ", children: [{ tag: "b", text: "正常" }] },
  ],
};

// 查找第 2 个 <li>：得层层 find + filter，根本没法用路径直达
const ul = doc.children.find((n) => n.tag === "ul");
const lis = ul.children.filter((n) => n.tag === "li");
const secondLi = lis[1]?.text;                // "工位 B"

// 找 <p> 里的 <b> 文本，还得区分 .text 和 .children
const p = doc.children.find((n) => n.tag === "p");
const boldText = p.children.find((n) => n.tag === "b")?.text;

// 删除第 2 个 <li>：先算真实数组下标再 splice
const rawIdx = ul.children.indexOf(lis[1]);
if (rawIdx >= 0) ul.children.splice(rawIdx, 1);`,
        veCode: `import { Data } from "ve";

// 原生支持：严格插入顺序 + 同名节点(li#0 / li#1 / li#2) + 节点自身值与子节点共存
const doc = new Data("body");
doc.append("h1").set("产线监控");

const ul = doc.append("ul");
ul.append("li").set("工位 A");
ul.append("li").set("工位 B");
ul.append("li").set("工位 C");

const p = doc.append("p").set("状态: ");      // 既有自身文本值
p.append("b").set("正常");                    // 又有子标签 <b>

// 路径直达第 2 个 <li> / <p><b> / 列出所有同名键
const secondLi = doc.find("ul/li#1").get();   // "工位 B"
const boldText = doc.find("p/b").get();       // "正常"
const allLis = ul.children("li");             // [li#0, li#1, li#2]
ul.ls();                                      // ["li#0", "li#1", "li#2"]

// 删除第 2 个 <li>：一行按 key 精准删除
ul.remove("li", 1);`,
      },
    ],
  },

  "data-py": {
    tabs: [
      {
        id: "crud",
        label: "真实业务：全局 Manager + 多层穿透 + 动静混放",
        plainTitle: "普通 Python 单例 Manager + Dataclass + 可变配置字典（AI 常见）",
        veTitle: "VE Python 动静分离（Data 管实时 / Asset 管高频只读）",
        plainCode: `import json, copy
from dataclasses import dataclass, field
from typing import Dict, Optional

@dataclass
class Joint:
    temp: float = 25.0
    torque: float = 0.0

@dataclass
class Arm:
    joints: Dict[str, Joint] = field(default_factory=dict)

@dataclass
class Station:
    arms: Dict[str, Arm] = field(default_factory=dict)

# AI 经典：全局单例 Manager + 穿 4 层判空 + 静态限位表塞可变 dict 怕被误改
class StationManager:
    _inst: Optional["StationManager"] = None
    def __init__(self):
        self._stations: Dict[str, Station] = {}
        self._limits: dict = json.load(open("limits.json"))  # 静态标定表仍是可变 dict

    @classmethod
    def instance(cls) -> "StationManager":
        if cls._inst is None:
            cls._inst = cls()
        return cls._inst

    def set_joint_temp(self, st_id: str, arm_id: str, j_id: str, temp: float):
        st = self._stations.setdefault(st_id, Station())
        arm = st.arms.setdefault(arm_id, Arm())
        arm.joints.setdefault(j_id, Joint()).temp = temp

    def is_overheat(self, st_id: str, arm_id: str, j_id: str) -> bool:
        st = self._stations.get(st_id)
        if not st or arm_id not in st.arms:
            return False
        joint = st.arms[arm_id].joints.get(j_id)
        limit = self._limits.get(arm_id, {}).get(j_id, {}).get("max_temp", 70.0)
        return joint is not None and joint.temp > limit

    def get_arm_limits(self, arm_id: str) -> dict:
        # 防止业务侧误改静态标定表，每次导出都要 deepcopy
        return copy.deepcopy(self._limits.get(arm_id, {}))`,
        veCode: `from ve import Asset, a, asset, d

# 静态资产（标定表 / 关节限位）：启动加载挂载一次，运行期高频只读、永不修改
asset.mount("limits", Asset.open("limits.bin"))

# 动态数据（实时温度）：无需单例 Manager / 无需 4 层穿透，路径直达
d("stations/lineA/arm1/j3/temp").update(74.2)

# 高频判定：Data 读实时值 + Asset 读静态限位（≤12 子节点零 dict，防误改）
temp = d("stations").get("lineA/arm1/j3/temp", default=0.0)
max_temp = a("limits/arm1/j3/max_temp").get(default=70.0)
overheat = temp > max_temp

# 删除动态工位：一行清理并自动冒泡，与静态 Asset 互不干扰
d("stations/lineA").remove("arm1")`,
      },
      {
        id: "events",
        label: "真实业务：采集→告警→日志 多服务解耦",
        plainTitle: "普通 Python 全局 EventBus + 手写防重入/批量合并",
        veTitle: "VE Python watch 冒泡 + batch 合并",
        plainCode: `# 业务常拆成 Collector / AlarmService / AuditLogger，靠全局 EventBus 硬连
class EventBus:
    def __init__(self):
        self._subs = {}
        self._pending = []
        self._batching = False

    def on(self, topic, fn):
        self._subs.setdefault(topic, []).append(fn)

    def emit(self, topic, payload):
        if self._batching:
            self._pending.append((topic, payload))
            return
        for fn in self._subs.get(topic, ()):
            fn(payload)

    def flush(self):
        self._batching = False
        items, self._pending = self._pending, []
        for topic, payload in items:
            self.emit(topic, payload)

# 采集线程写数据时，必须同时操作 Manager + 手动 emit 事件
bus = EventBus()
mgr = StationManager.instance()
bus._batching = True
mgr.set_joint_temp("lineA", "arm1", "j3", 75.0)
bus.emit("temp_changed", {"path": "lineA/arm1/j3", "temp": 75.0})
mgr.set_joint_temp("lineA", "arm1", "j4", 61.2)
bus.emit("temp_changed", {"path": "lineA/arm1/j4", "temp": 61.2})
bus.flush()`,
        veCode: `from ve import batch, d

# 告警与审计直接订阅数据树，与采集代码完全解耦（限定深度 watch_all，拒绝整树盲目 watch）
d("stations").watch_all(True, 4)
d("stations").on_activated(
    lambda ev: d(f"alarms/{ev.source.path()}").set(ev.value)
    if ev.op == "set" and ev.source.name() == "temp" and ev.value > 70
    else None
)

# 采集线程只管改数据；with batch() 自动合并同帧事件与网络增量
with batch():
    d("stations/lineA/arm1/j3/temp").update(75.0)
    d("stations/lineA/arm1/j4/temp").update(61.2)`,
      },
    ],
  },

  "data-mix": {
    tabs: [
      {
        id: "sync",
        label: "Py → React 实时增量同步",
        plainTitle: "普通 FastAPI WS + React useEffect/useState（AI 常见）",
        veTitle: "VE 后端 + React useData/useChildren（零协议）",
        plainCode: `# === Python 后端（FastAPI + WS 连接池 + 手动广播）===
clients = set()
devices = {"dev_0000": {"m0": 1.0}}

@app.websocket("/ws")
async def ws_endpoint(ws: WebSocket):
    await ws.accept(); clients.add(ws)
    await ws.send_json({"type": "snapshot", "devices": devices})
    try:
        while True:
            msg = await ws.receive_json()
            devices[msg["id"]][msg["k"]] = msg["v"]
            await broadcast({"type": "delta", "changes": [msg]})
    except WebSocketDisconnect:
        clients.discard(ws)

async def broadcast(payload):
    for c in list(clients):
        try: await c.send_json(payload)
        except Exception: clients.discard(c)

// === React 前端（手写 WS + 重连 + 整树浅拷贝导致列表反复重绘）===
function DeviceBoard() {
  const [devices, setDevices] = useState({});
  useEffect(() => {
    let ws, timer, alive = true;
    const open = () => {
      ws = new WebSocket("ws://host/ws");
      ws.onmessage = (e) => {
        const m = JSON.parse(e.data);
        if (m.type === "snapshot") setDevices(m.devices);
        else if (m.type === "delta") {
          setDevices((prev) => {
            const next = { ...prev };
            for (const c of m.changes) next[c.id] = { ...prev[c.id], [c.k]: c.v };
            return next;
          });
        }
      };
      ws.onclose = () => alive && (timer = setTimeout(open, 1000));
    };
    open();
    return () => { alive = false; clearTimeout(timer); ws?.close(); };
  }, []);
  // 每次 delta 都会触发整个 DeviceBoard 重渲染，还得套 React.memo + useCallback
  return Object.entries(devices).map(([id, d]) => <div key={id}>{d.m0}</div>);
}`,
        veCode: `# === Python 后端 ===
from ve import batch, create_app, d, default_hub

app = create_app(default_hub)

# 改数据即自动冒泡增量推送（多端扇出 + 0 回声 + 断线自动恢复）
with batch():
    d("bench/devices/dev_0000/m0").set(42.0)
    d("bench/tick").set(1)

// === React 前端（零 WS 协议代码，单叶精准重绘）===
import ve from "ve";
import { useChildren, useData } from "ve/react";

ve.connect("ws://host/ws", { subscribePaths: ["bench/devices"] });

function DeviceBoard() {
  const list = useChildren("bench/devices");       // 仅设备增删时重绘
  return list.map(({ key }) => <DeviceRow key={key} id={key} />);
}
function DeviceRow({ id }) {
  const m0 = useData(\`bench/devices/\${id}/m0\`, 0); // 仅 m0 变化重绘本行
  return <div>{id}: {m0}</div>;
}`,
      },
      {
        id: "schema",
        label: "跨语言无损 Schema (BinS)",
        plainTitle: "普通 JSON 序列化（丢失结构语义）",
        veTitle: "VE schema.bin（C++ BinS 兼容无损）",
        plainCode: `# 普通 JSON 无法同时表达“节点自身值 + 子节点列表”
# 也无法保留同名重复键 item#0/item#1 与二进制 bytes
payload = {
    "_value": "root-value",           # 必须手写约定字段
    "_children": [
        {"name": "temp", "val": 36.5},
        {"name": "item", "val": "first"},
        {"name": "item", "val": "second"},
        {"name": "", "val": "anon0"},
        {"name": "raw", "b64": base64.b64encode(b"\\x01\\x02").decode()},
    ],
}
raw = json.dumps(payload).encode()

// JS 侧还要手写一套对称的解码 + base64 还原
const obj = JSON.parse(new TextDecoder().decode(raw));
const rawBytes = Uint8Array.from(atob(obj._children[4].b64), c => c.charCodeAt(0));`,
        veCode: `# Python 端：1 行导出 C++ BinS 兼容二进制
raw = schema.from_data("bin", d("interop_src"))

// JS 端：无损还原（值+子节点共存 / 同名 / 匿名 / Uint8Array 全保真）
const dst = new Data("interop");
schema.toData("bin", dst, new Uint8Array(buf));
dst.get();             // "root-value"
dst.find("item#1").get(); // "second"
dst.find("#3").get();     // "anon0"
dst.find("raw").get();    // Uint8Array([1, 2, 3, 254, 255])`,
      },
    ],
  },

  "cmd-js": {
    tabs: [
      {
        id: "crud",
        label: "跨模块命令解耦：注册 & 执行（无需 ve/react）",
        plainTitle: "普通前端 React Context / 全局 EventBus 写法（AI 常见）",
        veTitle: "VE JS 纯 cmd.reg / cmd.run（零 Context / 零 Hook）",
        plainCode: `// 场景：工具栏按钮点击「回零」，要触发机械臂模块里的动作并拿到结果/报错
// 普通做法：建 Context + Provider 包裹 App，或手写全局 CommandBus
const ActionCtx = createContext(null);

function ActionProvider({ children }) {
  const mapRef = useRef(new Map());
  const api = useMemo(() => ({
    reg(name, fn) { mapRef.current.set(name, fn); },
    unreg(name) { mapRef.current.delete(name); },
    async run(name, params) {
      const fn = mapRef.current.get(name);
      if (!fn) return { ok: false, error: \`unknown: \${name}\` };
      try {
        return { ok: true, data: await fn(params) };
      } catch (e) {
        return { ok: false, error: String(e?.message ?? e) };
      }
    },
  }), []);
  return <ActionCtx.Provider value={api}>{children}</ActionCtx.Provider>;
}

// 1. 机械臂控制模块：得从 Context 拿 bus 才能注册
function useArmController() {
  const bus = useContext(ActionCtx);
  useEffect(() => {
    bus.reg("arm.home", ({ speed }) => resetArm(speed));
    return () => bus.unreg("arm.home");
  }, [bus]);
}

// 2. 工具栏按钮：还得挂在 ActionProvider 子树里才能调
function HomeButton() {
  const bus = useContext(ActionCtx);
  return <button onClick={() => bus.run("arm.home", { speed: 1 })}>回零</button>;
}`,
        veCode: `import { cmd } from "ve";

// 1. 机械臂模块（纯 JS/TS，不依赖 React）：直接注册命令
cmd.reg("arm.home", ({ speed = 1 }) => resetArm(speed), { desc: "机械臂回零" });

// 2. 任意按钮或业务逻辑（React / Vue / 原生 JS 通用）：直接 cmd.run，零 Provider
async function onHomeClick() {
  const res = await cmd.run("arm.home", { speed: 1 });
  if (!res.isSuccess()) alert(res.message); // 内置统一 Result 与异常隔离
}

// 卸载模块时注销
cmd.unreg("arm.home");`,
      },
    ],
  },

  "cmd-py": {
    tabs: [
      {
        id: "crud",
        label: "注册 / 注销 / 异步执行",
        plainTitle: "普通 Python 手写命令路由器",
        veTitle: "VE Python @cmd.reg / await cmd.run",
        plainCode: `import asyncio
from dataclasses import dataclass
from typing import Any, Callable, Dict

@dataclass
class CmdResult:
    ok: bool
    data: Any = None
    message: str = ""

class CommandRouter:
    def __init__(self):
        self._handlers: Dict[str, Callable] = {}
        self._descs: Dict[str, str] = {}

    def reg(self, name: str, desc: str = ""):
        def deco(fn: Callable):
            self._handlers[name] = fn
            self._descs[name] = desc
            return fn
        return deco

    def unreg(self, name: str) -> bool:
        self._descs.pop(name, None)
        return self._handlers.pop(name, None) is not None

    async def run(self, name: str, params: Dict[str, Any] = None) -> CmdResult:
        fn = self._handlers.get(name)
        if fn is None:
            return CmdResult(False, message=f"unknown: {name}")
        try:
            out = fn(**(params or {}))
            if asyncio.iscoroutine(out):
                out = await out
            return CmdResult(True, data=out)
        except Exception as exc:
            return CmdResult(False, message=str(exc))

router = CommandRouter()

@router.reg("math.add", desc="两数相加")
def add(a: int = 0, b: int = 0) -> int:
    return a + b

res = await router.run("math.add", {"a": 3, "b": 4})`,
        veCode: `from ve import cmd

# 装饰器注册：自动支持同步/异步 + 自动解包参数 + 内置异常隔离与自省
@cmd.reg("math.add", desc="两数相加")
def add(a: int = 0, b: int = 0) -> int:
    return a + b

# 统一异步执行 & 注销
res = await cmd.run("math.add", {"a": 3, "b": 4})
cmd.unreg("math.add")`,
      },
    ],
  },

  "cmd-mix": {
    tabs: [
      {
        id: "rpc",
        label: "JS → Python 统一命令调用 · async 异步确认 · batch 批处理",
        plainTitle: "普通 FastAPI HTTP + Pydantic + 手写后台任务轮询",
        veTitle: "VE 统一 cmd.reg / cmd.run / async / batch（与 C++ 协议一致）",
        plainCode: `# === Python 后端：每个接口手写 Pydantic + HTTP 路由 + 后台任务表 ===
class EchoReq(BaseModel):
    seq: int
    payload: str

@app.post("/api/echo")
async def api_echo(req: EchoReq):
    return {"seq": req.seq, "echo": req.payload}

jobs: dict[str, dict] = {}
@app.post("/api/job", status_code=202)
async def start_job(payload: str):
    jid = str(uuid.uuid4())
    jobs[jid] = {"done": False}
    async def _bg():
        await asyncio.sleep(0.02)
        jobs[jid] = {"done": True, "upper": payload.upper()}
    asyncio.create_task(_bg())
    return {"job_id": jid}

@app.get("/api/job/{jid}")
async def poll_job(jid: str):
    return jobs.get(jid, {"done": False})

// === 前端（React/JS）：手写 fetch + 轮询定时器 + 逐个串行请求 ===
async function onRun() {
  const r1 = await fetch("/api/echo", {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ seq: 1, payload: "ping" }),
  }).then((r) => r.json());
  const { job_id } = await fetch("/api/job?payload=hello", { method: "POST" }).then((r) => r.json());
  while (true) {
    const st = await fetch(\`/api/job/\${job_id}\`).then((r) => r.json());
    if (st.done) return { r1, st };
    await new Promise((r) => setTimeout(r, 30));
  }
}`,
        veCode: `# === Python 后端（零 Pydantic / 零 HTTP 路由）===
@cmd.reg("bench.rpc_echo", desc="回显")
async def rpc_echo(seq: int = 0, payload: str = "ping"):
    return {"seq": seq, "echo": payload}

@cmd.reg("bench.async_job", desc="耗时任务")
async def async_job(payload: str = "hello"):
    await asyncio.sleep(0.02)
    return {"done": True, "upper": payload.upper()}

// === 前端（C++ / Py / JS 三端统一的 Envelope v2.1）===
import ve, { cmd } from "ve";

const link = await ve.connect("ws://host/ws");

// 1. 直接调命令（复用 WS）
const res = await cmd.run("bench.rpc_echo", { seq: 1, payload: "ping" });

// 2. async: true 两阶段异步机制（立即收到 accepted: true，完成后同 id 推送结果，零轮询！）
const job = await link.call("bench.async_job", { payload: "hello" }, { async: true });

// 3. batch 扁平批量执行
const [a, b] = await link.batch([
  { cmd: "bench.rpc_echo", params: { seq: 1, payload: "a" } },
  { cmd: "bench.rpc_echo", params: { seq: 2, payload: "b" } },
]);`,
      },
    ],
  },
};

/** Count effective non-empty, non-comment code lines honestly from raw text. */
export function countLOC(code) {
  const lines = code.split("\n");
  let effective = 0;
  for (const raw of lines) {
    const t = raw.trim();
    if (!t) continue;
    if (t.startsWith("//") || t.startsWith("#")) continue;
    effective++;
  }
  return { total: lines.length, effective, chars: code.length };
}

function escapeHtml(s) {
  return s
    .replace(/&/g, "&amp;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;");
}

function renderLines(code) {
  return code
    .split("\n")
    .map((line, idx) => {
      const trimmed = line.trim();
      const isComment = trimmed.startsWith("//") || trimmed.startsWith("#");
      const cls = isComment ? ' class="cm"' : "";
      return `<div class="cl"><span class="ln">${idx + 1}</span><span${cls}>${escapeHtml(line) || " "}</span></div>`;
    })
    .join("");
}

/**
 * Mount interactive side-by-side code comparison card into container `mountId`.
 */
export function mountCodeCard(pageId, mountEl) {
  const spec = CODE_COMPARISONS[pageId];
  if (!spec || !mountEl) return;

  let activeIdx = 0;
  const render = () => {
    const tab = spec.tabs[activeIdx];
    const pLoc = countLOC(tab.plainCode);
    const vLoc = countLOC(tab.veCode);
    const savedPct = Math.max(0, Math.round((1 - vLoc.effective / Math.max(1, pLoc.effective)) * 100));
    const ratio = (pLoc.effective / Math.max(1, vLoc.effective)).toFixed(1);

    const tabBtns =
      spec.tabs.length > 1
        ? `<div class="code-tabs">${spec.tabs
            .map(
              (t, i) =>
                `<button class="tab-btn ${i === activeIdx ? "active" : ""}" data-tab="${i}">${t.label}</button>`
            )
            .join("")}</div>`
        : "";

    mountEl.innerHTML = `
      <div class="code-head">
        <div>
          <h3>实际代码并排对比 · ${tab.label}</h3>
          ${tabBtns}
        </div>
        <div class="loc-pills">
          <span class="pill plain">普通写法：<b>${pLoc.effective}</b> 有效行</span>
          <span class="pill ve">VE 写法：<b>${vLoc.effective}</b> 有效行</span>
          <span class="pill save">减少 <b>${savedPct}%</b>（精简 ${ratio}×）</span>
        </div>
      </div>
      <div class="code-grid">
        <div class="code-pane plain-pane">
          <div class="pane-title"><span>${tab.plainTitle}</span><span>${pLoc.effective} LOC / ${pLoc.chars} chars</span></div>
          <pre class="code-pre">${renderLines(tab.plainCode)}</pre>
        </div>
        <div class="code-pane ve-pane">
          <div class="pane-title"><span>${tab.veTitle}</span><span>${vLoc.effective} LOC / ${vLoc.chars} chars</span></div>
          <pre class="code-pre">${renderLines(tab.veCode)}</pre>
        </div>
      </div>
    `;

    mountEl.querySelectorAll("[data-tab]").forEach((btn) => {
      btn.addEventListener("click", () => {
        activeIdx = Number(btn.dataset.tab);
        render();
      });
    });
  };

  render();
}
