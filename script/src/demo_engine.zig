// demo_engine.zig —— 宿主注入对象 / 借用返回 / 属性对 / 重载 / 默认参数 / 容器 / 错误通道

const std = @import("std");
const capella = @import("capella");

fn print(comptime fmt: []const u8, args: anytype) void {
    var buf: [512]u8 = undefined;
    const s = std.fmt.bufPrint(&buf, fmt, args) catch "fmt-error";
    capella.log(s);
}

pub fn main() void {
    capella.log("== demo_engine: injected engine / entities / properties / overloads ==");

    // ── 宿主注入的全局对象(borrow 句柄 + shared_ptr 保活锚) ──
    var engine = capella.engine();
    defer engine.release();

    print("engine version={d} (static method)", .{capella.Engine_version()});
    const name = capella.Engine_name(engine);
    print("engine name=[{s}] (string return)", .{name});

    // ── spawn: 构造器带默认参数, 完整签名版 ──
    var hero = capella.Engine_spawn(engine, "hero", 100.0);
    defer hero.release();
    print("spawned [{s}] hp={d} alive={any}",
          .{ capella.Entity_getName(hero), capella.Entity_get_health(hero), capella.Entity_isAlive(hero) });

    // 默认参数版(_default 后缀: 反射 DefaultLiteral 烘焙)
    var minion = capella.Engine_spawn_default(engine, "minion");
    defer minion.release();
    print("spawn_default [{s}] hp={d}", .{ capella.Entity_getName(minion), capella.Entity_get_health(minion) });

    // ── 属性对(REFLECT_PROPERTY 烘焙为 get/set) + 字符串写 ──
    capella.Entity_set_health(hero, 50.0);
    capella.Entity_setName(hero, "hero-prime");
    print("after setName/setHealth: [{s}] hp={d}",
          .{ capella.Entity_getName(hero), capella.Entity_get_health(hero) });

    // ── 可空借用返回(找不到 → 句柄 0) ──
    var found = capella.Engine_find(engine, "hero-prime");
    defer found.release();
    print("find(hero-prime) hp={d}", .{capella.Entity_get_health(found)});
    var missing = capella.Engine_find(engine, "ghost");
    defer missing.release();
    print("find(ghost) handle={d} (0 = null borrow)", .{missing.handle});

    // ── tick 推进全部实体 + 统计 ──
    capella.Engine_tick(engine);
    print("after tick: count={d} totalHealth={d}",
          .{ capella.Engine_count(engine), capella.Engine_totalHealth(engine) });

    // ── 方法重载组: log(msg) 与 log(level,msg) → _o2 后缀 ──
    capella.Engine_log(engine, "plain log (overload 1)");
    capella.Engine_log_o2(engine, capella.LogLevel.Warn, "leveled log (overload 2)");

    // ── 字符串返回值(宿主写入 guest 缓冲, 两段式) ──
    const stats = capella.Engine_stats(engine);
    print("stats=[{s}]", .{stats});

    // ── 容器包装类 + 越界异常(错误通道) ──
    var list = capella.IntList_new();
    defer list.release();
    capella.IntList_push(list, 1);
    capella.IntList_push(list, 2);
    capella.IntList_push(list, 3);
    capella.IntList_push(list, 4);
    print("IntList size={d} sum={d}", .{ capella.IntList_size(list), capella.IntList_sum(list) });
    const oob = capella.IntList_at(list, 99); // 宿主抛 out_of_range → 0 + 错误通道
    print("IntList.at(99)={d} lastError=[{s}]", .{ oob, capella.lastError() });

    // ── 收尾: 清空实体(宿主侧 C++ 断言依赖此状态) ──
    capella.Engine_killAll(engine);
    print("after killAll: count={d}", .{capella.Engine_count(engine)});

    capella.log("demo_engine: OK");
}
