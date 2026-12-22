// api_test.cpp - automated checks of the embedding API (hot reload, globals,
// native bindings, errors). Exit code 0 = all passed.
//
// Build: g++ -std=c++17 -I../include ../src/*.cpp api_test.cpp -o api_test
#include "taipan.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <string>

static int failures = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
            failures++;                                                      \
        }                                                                    \
    } while (0)

static void writeFile(const char* path, const std::string& text) {
    std::ofstream(path, std::ios::binary) << text;
}

struct Counter {
    int value = 0;
    void add(int n) { value += n; }
};

static std::string captured;

static void testHotReload() {
    writeFile("reload_test.tp", R"(
int counter = 0
class Goblin {
    int x = 0
    func step() { x += 1 }
}
Goblin g = Goblin()
coroutine patrol() {
    while true {
        g.step()
        counter += 1
        wait(1.0)
    }
}
start patrol()
func speed() -> int { return 1 }
)");
    TaipanState* s = taipan_create();
    taipan_set_bytecode_cache(s, false);
    CHECK(taipan_load_file(s, "reload_test.tp"));
    CHECK(taipan_run(s));
    taipan_update(s, 1.0);
    taipan_update(s, 1.0);
    CHECK(taipan_get_global(s, "counter").asInt() == 3);
    CHECK(taipan_call_function(s, "speed").asInt() == 1);

    writeFile("reload_test.tp", R"(
int counter = 0
class Goblin {
    int x = 0
    int y = 7
    func step() { x += 10 }
    func getY() -> int { return y }
}
Goblin g = Goblin()
coroutine patrol() {
    while true {
        g.step()
        counter += 1
        wait(1.0)
    }
}
start patrol()
func speed() -> int { return 2 }
func goblinX() -> int { return g.x }
func goblinY() -> int { return g.getY() }
int reloads = 0
func onReload() { reloads += 1 }
)");
    CHECK(taipan_reload_file(s, "reload_test.tp"));
    CHECK(taipan_get_global(s, "counter").asInt() == 3);      // state preserved
    CHECK(taipan_call_function(s, "speed").asInt() == 2);     // new code
    CHECK(taipan_coroutine_count(s) == 1);                    // patrol not restarted
    CHECK(taipan_get_global(s, "reloads").asInt() == 1);      // onReload ran
    CHECK(taipan_call_function(s, "goblinX").asInt() == 3);   // same instance
    taipan_update(s, 1.0);
    CHECK(taipan_call_function(s, "goblinX").asInt() == 13);  // running coroutine uses the new method
    CHECK(taipan_call_function(s, "goblinY").asInt() == 0);   // new field: zero value on old instances
    CHECK(taipan_get_global(s, "counter").asInt() == 4);
    taipan_destroy(s);
    std::remove("reload_test.tp");
}

static void testBindings() {
    TaipanState* s = taipan_create();
    taipan_set_bytecode_cache(s, false);
    taipan_set_print_handler(s, [](const std::string& line) { captured += line + "\n"; });
    std::string errors;
    taipan_set_error_handler(s, [&errors](const std::string& e) { errors += e; });
    Counter counter;
    taipan_register_class(s, "Counter").property("value", &Counter::value).method("add", &Counter::add);
    taipan_register_function(s, "game.counter", [&counter](TaipanArgs) {
        return TaipanValue::fromObject("Counter", &counter);
    }, "() -> Counter");
    taipan_register_function(s, "game.twice", [](TaipanArgs args) {
        return args.call(args[0], {TaipanValue::fromInt(21)});
    }, "(func) -> any");
    taipan_register_function(s, "game.fail", [](TaipanArgs args) -> TaipanValue {
        args.error("engine said no");
    });

    // a typed native signature is checked at load time
    CHECK(!taipan_load_string(s, "Counter c = game.counter()\nc.add(\"x\")\n", "typed.tp"));
    CHECK(errors.find("expected 'int', found 'str'") != std::string::npos);
    errors.clear();

    CHECK(taipan_load_string(s, R"(
Counter c = game.counter()
c.add(5)
c.value += 2
int r = toInt(game.twice((int x) -> x * 2))
print("r", r)
try {
    game.fail()
} catch e {
    print("caught", e)
}
int playerHealth = 100
func addHealth(int n) -> int {
    playerHealth += n
    return playerHealth
}
)", "bindings.tp"));
    CHECK(taipan_run(s));
    CHECK(counter.value == 7);
    CHECK(captured.find("r 42") != std::string::npos);
    CHECK(captured.find("caught engine said no") != std::string::npos);
    taipan_set_global_int(s, "playerHealth", 150);
    CHECK(taipan_call_function(s, "addHealth", {TaipanValue::fromInt(5)}).asInt() == 155);
    CHECK(taipan_call_ok(s));
    taipan_call_function(s, "doesNotExist");
    CHECK(!taipan_call_ok(s));

    // stale handles are catchable errors, not crashes
    taipan_invalidate_object(s, &counter);
    CHECK(taipan_load_string(s, R"(
Counter c = game.counter()
print("fresh", c.value)
)", "fresh.tp"));
    CHECK(taipan_run(s));
    CHECK(captured.find("fresh 7") != std::string::npos);
    taipan_destroy(s);
}

static void testRuntimeError() {
    TaipanState* s = taipan_create();
    taipan_set_bytecode_cache(s, false);
    std::string errors;
    taipan_set_error_handler(s, [&errors](const std::string& e) { errors += e; });
    CHECK(taipan_load_string(s, "list<int> xs = [1]\nfunc f() -> int {\n    return xs[5]\n}\nf()\n", "rt.tp"));
    CHECK(!taipan_run(s));
    CHECK(errors.find("error: index out of range") != std::string::npos);
    CHECK(errors.find("--> rt.tp:3:12") != std::string::npos);
    CHECK(errors.find("traceback: f (rt.tp:3) <- <main> (rt.tp:5)") != std::string::npos);
    taipan_destroy(s);
}

struct Vector3 {
    float x = 0, y = 0, z = 0;
    Vector3() = default;
    Vector3(float ax, float ay, float az) : x(ax), y(ay), z(az) {}
    Vector3 operator+(const Vector3& o) const { return {x + o.x, y + o.y, z + o.z}; }
    Vector3 operator-(const Vector3& o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vector3 operator*(float k) const { return {x * k, y * k, z * k}; }
    bool operator==(const Vector3& o) const { return x == o.x && y == o.y && z == o.z; }
    float magnitude() const { return std::sqrt(x * x + y * y + z * z); }
    static float Distance(Vector3 a, Vector3 b) { return (a - b).magnitude(); }
};

struct Transform {
    Vector3 position;
};

struct GameObject {
    Transform* transform = nullptr;
};

static void registerVector3(TaipanState* s) {
    taipan_register_value<Vector3>(s, "Vector3")
        .constructor<Vector3(float, float, float)>()
        .property("x", &Vector3::x)
        .property("y", &Vector3::y)
        .property("z", &Vector3::z)
        .method("magnitude", &Vector3::magnitude)
        .op("+", [](const Vector3& a, const Vector3& b) { return a + b; })
        .op("-", [](const Vector3& a, const Vector3& b) { return a - b; })
        .op("-", [](const Vector3& a) { return a * -1.0f; })
        .op("*", [](const Vector3& a, float k) { return a * k; })
        .op("*", [](float k, const Vector3& a) { return a * k; })
        .op("==", [](const Vector3& a, const Vector3& b) { return a == b; })
        .staticMethod("Distance", &Vector3::Distance)
        .constant("zero", Vector3(0, 0, 0))
        .constant("up", Vector3(0, 1, 0))
        .toString([](const Vector3& v) {
            char buf[96];
            std::snprintf(buf, sizeof buf, "(%g, %g, %g)", v.x, v.y, v.z);
            return std::string(buf);
        });
}

static void testValueTypes() {
    // Unity-style vector math: value types with operators, constructors and
    // static members, read and written through a native property
    TaipanState* s = taipan_create();
    taipan_set_bytecode_cache(s, false);
    std::string errors, log;
    taipan_set_error_handler(s, [&errors](const std::string& e) { errors += e; });
    registerVector3(s);
    taipan_set_gc_tiny(s, true); // exercise incremental collection of value objects
    Transform player;
    Transform enemyTransform;
    GameObject enemy;
    enemy.transform = &enemyTransform;
    taipan_register_class(s, "Transform").property("position", &Transform::position);
    taipan_register_class(s, "GameObject").property("transform", &GameObject::transform);
    taipan_bind_function(s, "Scene.enemy", [&enemy]() { return TaipanValue::fromObject("GameObject", &enemy); });
    taipan_bind_function(s, "Scene.player", [&player]() { return TaipanValue::fromObject("Transform", &player); });
    taipan_bind_function(s, "Input.GetAxis2", [](std::string axis) {
        return axis == "Move" ? Vector3(0, 0, 1) : Vector3();
    });
    taipan_bind_function(s, "Debug.Log", [&log](std::string msg) { log += msg + "\n"; });

    CHECK(taipan_load_string(s, R"(
float speed = 4.0
func update(Transform self, float dt) {
    Vector3 dir = Input.GetAxis2("Move")
    self.position += dir * speed * dt
}
Transform t = Scene.player()
update(t, 0.5)
t.position = t.position + 2.0 * Vector3.up
float d = Vector3.Distance(t.position, Vector3.zero)
Debug.Log(f"pos {t.position} dist {d}")
Vector3 n = -Input.GetAxis2("Move")
Debug.Log(f"{n.z} {Vector3(1, 0, 0) == Vector3(1, 0, 0)} {Vector3(1, 0, 0) == Vector3.up} {n.magnitude()}")
dict<Vector3, str> cells = {Vector3(1, 2, 3): "rock"}
Debug.Log(cells[Vector3(1, 2, 3)])
list<Vector3> trail = []
for int i in range(2000) {
    trail.add(Vector3(i, 0, 0) * 2.0)
}
func offset(Vector3 v) -> Vector3 { return v + Vector3(0, 0, 10) }
func enemyUpdate(GameObject self, float dt) {
    Vector3 dir = Input.GetAxis2("Move")
    self.transform.position += dir * speed * dt
}
enemyUpdate(Scene.enemy(), 0.25)
)", "unity.tp"));
    CHECK(taipan_run(s));
    CHECK(errors.empty());
    CHECK(player.position == Vector3(0, 2, 2));
    CHECK(enemyTransform.position == Vector3(0, 0, 1));
    CHECK(log.find("pos (0, 2, 2) dist 2.82") != std::string::npos);
    CHECK(log.find("-1.0 true false 1.0") != std::string::npos);
    CHECK(log.find("rock") != std::string::npos);
    if (!errors.empty()) std::printf("%s\n", errors.c_str());
    if (log.find("pos (0, 2, 2)") == std::string::npos) std::printf("log: %s\n", log.c_str());

    // values cross the API by copy
    taipan_gc_collect(s);
    TaipanValue r = taipan_call_function(s, "offset", {TaipanValue::fromValue(Vector3(1, 1, 1))});
    CHECK(r.isValue());
    const Vector3* v = r.asValue<Vector3>();
    CHECK(v && *v == Vector3(1, 1, 11));
    CHECK(r.toString() == "(1, 1, 11)");

    // value types are immutable; operators are type-checked
    CHECK(!taipan_load_string(s, "Vector3 v = Vector3(1, 2, 3)\nv.x = 5\n", "immut.tp"));
    CHECK(errors.find("value types are immutable") != std::string::npos);
    errors.clear();
    CHECK(!taipan_load_string(s, "Vector3 v = Vector3(1, 2, 3) * \"x\"\n", "badop.tp"));
    CHECK(errors.find("cannot apply '*'") != std::string::npos);
    errors.clear();
    CHECK(!taipan_load_string(s, "Vector3 v = Vector3(1, 2)\n", "badctor.tp"));
    CHECK(!errors.empty());
    errors.clear();
    taipan_destroy(s);
}

static void testBindings2() {
    // dump the registered API, then type-check a script against it in a
    // fresh state that has only the stub file
    TaipanState* host = taipan_create();
    Counter counter;
    taipan_register_class(host, "Counter").alias("counter").property("value", &Counter::value).method("add", &Counter::add);
    taipan_register_function(host, "game.counter", [&counter](TaipanArgs) {
        return TaipanValue::fromObject("Counter", &counter);
    }, "(int=) -> Counter");
    registerVector3(host);
    CHECK(taipan_dump_bindings(host, "api_test.tpi"));
    taipan_destroy(host);
    std::ifstream dumped("api_test.tpi");
    std::string tpi((std::istreambuf_iterator<char>(dumped)), std::istreambuf_iterator<char>());
    dumped.close();
    CHECK(tpi.find("value class Vector3 {") != std::string::npos);
    CHECK(tpi.find("func init(float a1, float a2, float a3)") != std::string::npos);
    CHECK(tpi.find("operator *(float a1, Vector3 a2) -> Vector3") != std::string::npos);
    CHECK(tpi.find("operator -() -> Vector3") != std::string::npos);
    CHECK(tpi.find("static func Distance(Vector3 a1, Vector3 a2) -> float") != std::string::npos);
    CHECK(tpi.find("static Vector3 zero") != std::string::npos);
    if (tpi.find("value class Vector3 {") == std::string::npos) std::printf("%s\n", tpi.c_str());

    TaipanState* tool = taipan_create();
    std::string errors;
    taipan_set_error_handler(tool, [&errors](const std::string& e) { errors += e; });
    CHECK(taipan_load_bindings(tool, "api_test.tpi"));
    CHECK(taipan_load_string(tool, "counter c = game.counter()\nc.add(c.value)\n", "stub_ok.tp"));
    CHECK(!taipan_load_string(tool, "counter c = game.counter()\nc.add(\"x\")\n", "stub_bad.tp"));
    CHECK(errors.find("expected 'int', found 'str'") != std::string::npos);
    errors.clear();
    CHECK(taipan_load_string(tool, R"(
Vector3 v = Vector3(1, 2, 3) + Vector3.zero * 2.0
float d = Vector3.Distance(v, Vector3.up) + v.magnitude() + v.x
Vector3 w = 2.0 * -v
bool same = v == w
)", "stub_vec.tp"));
    if (!errors.empty()) std::printf("%s\n", errors.c_str());
    CHECK(!taipan_load_string(tool, "Vector3 v = Vector3(1, 2, 3) * \"x\"\n", "stub_vec_bad.tp"));
    CHECK(!taipan_load_string(tool, "float f = Vector3.Distance(1, 2)\n", "stub_vec_bad2.tp"));
    errors.clear();
    CHECK(taipan_load_string(tool, "counter c = game.counter()\n", "stub_run.tp"));
    CHECK(!taipan_run(tool)); // stubs are declarations only
    CHECK(errors.find("declared in a binding file but the host did not register it") != std::string::npos);
    taipan_destroy(tool);
    std::remove("api_test.tpi");
}

static void testInstances() {
    // one environment per script instance (like a Lua environment per entity)
    writeFile("instance_test.tp", R"(
int hp = 100
str label = "unnamed"
coroutine regen() {
    while true {
        wait(1.0)
        hp += 1
    }
}
start regen()
func damage(int n) -> int {
    hp -= n
    return hp
}
func setLabel(str s) { label = s }
)");
    TaipanState* s = taipan_create();
    taipan_set_bytecode_cache(s, false);
    TaipanScript* a = taipan_script_new(s, "instance_test.tp");
    TaipanScript* b = taipan_script_new(s, "instance_test.tp");
    CHECK(a && b);
    CHECK(taipan_script_run(s, a) && taipan_script_run(s, b));
    CHECK(taipan_script_call(s, a, "damage", {TaipanValue::fromInt(30)}).asInt() == 70);
    CHECK(taipan_script_call(s, b, "damage", {TaipanValue::fromInt(5)}).asInt() == 95);
    taipan_script_call(s, a, "setLabel", {TaipanValue::fromString("goblin")});
    CHECK(taipan_script_get(s, a, "label").asString() == "goblin");
    CHECK(taipan_script_get(s, b, "label").asString() == "unnamed");   // separate globals
    CHECK(taipan_coroutine_count(s) == 2);                              // each instance started its own
    taipan_update(s, 1.0);
    CHECK(taipan_script_get(s, a, "hp").asInt() == 71);
    CHECK(taipan_script_get(s, b, "hp").asInt() == 96);
    taipan_script_set(s, b, "hp", TaipanValue::fromInt(500));
    CHECK(taipan_script_get(s, b, "hp").asInt() == 500);

    // hot reload updates every instance and keeps each one's state
    writeFile("instance_test.tp", R"(
int hp = 100
str label = "unnamed"
coroutine regen() {
    while true {
        wait(1.0)
        hp += 1
    }
}
start regen()
func damage(int n) -> int {
    hp -= n * 2
    return hp
}
func setLabel(str s) { label = s }
)");
    CHECK(taipan_reload_file(s, "instance_test.tp"));
    CHECK(taipan_script_get(s, a, "label").asString() == "goblin");
    CHECK(taipan_script_call(s, a, "damage", {TaipanValue::fromInt(1)}).asInt() == 69);
    CHECK(taipan_script_call(s, b, "damage", {TaipanValue::fromInt(1)}).asInt() == 498);
    CHECK(taipan_coroutine_count(s) == 2);                              // nothing restarted

    taipan_script_free(s, a);
    CHECK(taipan_coroutine_count(s) == 1);                              // a's coroutine stopped with it
    taipan_gc_collect(s);
    CHECK(taipan_script_call(s, b, "damage", {TaipanValue::fromInt(1)}).asInt() == 496);
    CHECK(!taipan_script_has_function(s, b, "missing"));
    taipan_script_free(s, b);
    taipan_destroy(s);
    std::remove("instance_test.tp");
}

static double numHalf(double x) { return x / 2; }
static int64_t numSame(int64_t x) { return x; }
static int numClamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static bool numPositive(float x) { return x > 0; }
static int numTotal = 0;
static void numAdd(int n) { numTotal += n; }
static double numRoot(double x) {
    if (x < 0) throw std::runtime_error("negative root");
    return std::sqrt(x);
}

static void testNumericFastPath() {
    // typed bindings over plain numbers take the unboxed path; anything else
    // (strings, missing arguments, errors) must behave like the boxed one
    TaipanState* s = taipan_create();
    taipan_set_bytecode_cache(s, false);
    std::string errors;
    taipan_set_error_handler(s, [&errors](const std::string& e) { errors += e; });
    captured.clear();
    taipan_set_print_handler(s, [](const std::string& m) { captured += m + "\n"; });
    taipan_register_class(s, "Num").staticMethod("half", &numHalf).staticMethod("same", &numSame)
        .staticMethod("clamp", &numClamp).staticMethod("positive", &numPositive).staticMethod("root", &numRoot);
    taipan_bind_function(s, "Num.add", &numAdd);
    taipan_bind_function(s, "Num.twice", [](float x) { return x * 2; });
    CHECK(taipan_load_string(s, R"(
func loose = Num.same
func looseClamp = Num.clamp
print("half", Num.half(3), Num.half(5.0))
print("same", Num.same(9007199254740993), loose(7.9))
print("clamp", Num.clamp(50, 0, 10), looseClamp(-3.5, -2, 2))
print("positive", Num.positive(2), Num.positive(-1.5))
print("twice", Num.twice(1.25))
for int i in range(1000) { Num.add(i) }
any text = "x"
try { Num.half(text) } catch err { print("text:", err) }
func f = Num.clamp
try { f(1) } catch err { print("missing:", err) }
try { Num.root(-1.0) } catch err { print("threw:", err) }
print("root", Num.root(16))
)", "num.tp"));
    CHECK(taipan_run(s));
    CHECK(errors.empty());
    CHECK(captured.find("half 1.5 2.5") != std::string::npos);
    CHECK(captured.find("same 9007199254740993 7") != std::string::npos);
    CHECK(captured.find("clamp 10 -2") != std::string::npos);
    CHECK(captured.find("positive true false") != std::string::npos);
    CHECK(captured.find("twice 2.5") != std::string::npos);
    CHECK(numTotal == 499500);
    CHECK(captured.find("text: expected 'float', found 'str'") != std::string::npos);
    CHECK(captured.find("missing: expected 3 arguments, found 1") != std::string::npos);
    CHECK(captured.find("threw: negative root") != std::string::npos);
    CHECK(captured.find("root 4.0") != std::string::npos);
    if (failures) std::printf("%s%s", captured.c_str(), errors.c_str());
    taipan_destroy(s);
}

// A host file reader serves scripts and their imports that exist nowhere on disk, the
// way an engine reads them out of an asset package.
static void testFileReader() {
    TaipanState* s = taipan_create();
    taipan_set_warnings(s, false);
    taipan_set_bytecode_cache(s, false);
    taipan_set_script_root(s, "virtual_pkg");
    taipan_set_file_reader(s, [](const std::string& path, std::string& out) {
        std::string p = path;
        for (char& c : p) if (c == '\\') c = '/';
        auto ends = [&](const std::string& tail) {
            return p.size() >= tail.size() && p.compare(p.size() - tail.size(), tail.size(), tail) == 0;
        };
        if (ends("virtual_pkg/main.tp")) {
            out = "import util.math2\nint answer = util.math2.twice(21)\n";
            return true;
        }
        if (ends("virtual_pkg/util/math2.tp")) {
            out = "func twice(int v) -> int { return v * 2 }\n";
            return true;
        }
        return false;
    });
    CHECK(taipan_load_file(s, "virtual_pkg/main.tp")); // dotted import resolved through the reader
    CHECK(taipan_run(s));
    CHECK(taipan_get_global(s, "answer").asInt() == 42);
    taipan_set_error_handler(s, [](const std::string&) {}); // the next failure is expected
    CHECK(!taipan_load_file(s, "virtual_pkg/missing.tp"));  // not the reader's, not on disk
    taipan_destroy(s);
}

// ---------------------------------------------------------------------------
// Limits: every script below tries to hang or exhaust the host.
// ---------------------------------------------------------------------------
static TaipanStop runLimited(const std::string& source, const TaipanLimits& limits, bool* ok = nullptr) {
    TaipanState* s = taipan_create();
    taipan_set_warnings(s, false);
    taipan_set_error_handler(s, [](const std::string&) {});
    taipan_set_print_handler(s, [](const std::string&) {});
    taipan_set_limits(s, limits);
    bool loaded = taipan_load_string(s, source.c_str(), "limited");
    if (!loaded) std::printf("does not compile: %s\n%s\n", source.substr(0, 200).c_str(), taipan_last_error(s).c_str());
    CHECK(loaded);
    auto t0 = std::chrono::steady_clock::now();
    bool ran = loaded && taipan_run(s);
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (ok) *ok = ran;
    TaipanStop stop = taipan_stop_reason(s);
    // stopped or not, nothing here may take long or keep more than the hard ceiling
    if (ms > 1000) std::printf("slow, %.0f ms: %s\n", ms, source.substr(0, 200).c_str());
    CHECK(ms < 1000);
    if (limits.maxHeapBytes) CHECK(taipan_heap_bytes(s) <= 2 * limits.maxHeapBytes + (1 << 20));
    // the state survives: a new budget runs new code
    if (stop == TaipanStop::Steps || stop == TaipanStop::Time) {
        taipan_reset_budget(s);
        CHECK(taipan_load_string(s, "int after = 0\nfor int i in range(100) { after += 1 }\n", "after"));
        CHECK(taipan_run(s));
        CHECK(taipan_get_global(s, "after").asInt() == 100);
    }
    taipan_destroy(s);
    return stop;
}

static void testLimits() {
    TaipanLimits l;
    l.maxSteps = 200000;
    l.maxHeapBytes = 8 << 20;
    const char* steps[] = {
        "while true { }",
        "for int i in range(1000000000) { }",
        "func f() { f2() }\nfunc f2() { }\nwhile true { f() }",
        // not catchable
        "while true { try { while true { } } catch e { } }",
        "func f(int n) { if n > 0 { f(n - 1)\n f(n - 1) } }\nf(60)",
        // callbacks from native code
        "list<int> a = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10]\nfunc g(int d) { a.forEach((int x) -> { if d > 0 { g(d - 1) } }) }\ng(10)",
        // operators call script code without a call instruction
        "class V { int n = 0\n operator +(V o) -> V { V r = V()\n r.n = this.n - 1\n if r.n > 0 { V x = r + o\n x = r + o }\n return r } }\nV v = V()\nv.n = 17\nV w = v + v",
        // a coroutine does not get its own budget
        "coroutine c() { while true { } }\nwhile true { start c() }",
        // a coroutine hits the limit, its parent must stop as well
        "coroutine c() { while true { } }\nstart c()\nwhile true { }",
        // cheap calls, expensive library functions
        "list<int> a = range(100000)\nwhile true { a.contains(-1) }",
        "list<int> a = range(100000)\nwhile true { a.sort() }",
        "str h = str.repeat(\"a\", 1000000)\nstr n = str.repeat(\"a\", 500000) + \"b\"\nstr.contains(h, n)",
        "str x = str.repeat(\"a\", 1000000)\nstr a = x + \"1\"\nstr b = x + \"2\"\nlist<str> l = []\nfor int i in range(20000) { l.add(a)\n l.add(b) }\nl.sort()",
        // shared references make the printed form exponential
        "list<any> a = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10]\nfor int i in range(8) { a = [a, a, a, a, a, a, a, a, a, a] }\nstr s = toStr(a)",
        "list<any> a = [1]\nfor int i in range(90) { a = [a, a] }\nstr s = json.stringify(a)",
    };
    for (const char* src : steps) {
        TaipanStop r = runLimited(src, l);
        if (r != TaipanStop::Steps) std::printf("expected a step stop (got %d): %s\n", (int)r, src);
        CHECK(r == TaipanStop::Steps);
    }

    TaipanLimits m;
    m.maxHeapBytes = 8 << 20;
    const char* memory[] = {
        "list<int> a = []\nwhile true { a.add(1) }",
        "list<int> a = range(1000000000000)",
        "str s = str.repeat(\"abcdefgh\", 1000000000)",
        "str s = \"x\"\nwhile true { s = s + s }",
        "str s = \"x\"\nwhile true { s = f\"{s}{s}\" }",
        "dict<int, int> d = {}\nint i = 0\nwhile true { d[i] = i\n i += 1 }",
        "list<any> a = []\nwhile true { a = [a] }",
        "class N { any next = null }\nN n = N()\nwhile true { N m = N()\n m.next = n\n n = m }",
        "coroutine c() { wait(1.0) }\nlist<any> a = []\nwhile true { a.add(start c()) }",
        "str a = str.repeat(\"a\", 100000)\nstr s = str.replace(a, \"a\", a)",
        "str a = str.repeat(\"a\", 1000000)\nlist<str> l = []\nfor int i in range(1000) { l.add(a) }\nstr s = l.join(\"\")",
        "list<int> a = range(400000)\nlist<any> b = []\nwhile true { b.add(a.copy()) }",
        "while true { try { list<int> a = []\n while true { a.add(1) } } catch e { } }",
    };
    for (const char* src : memory) {
        TaipanStop r = runLimited(src, m);
        if (r != TaipanStop::Memory) std::printf("expected a memory stop (got %d): %s\n", (int)r, src);
        CHECK(r == TaipanStop::Memory);
    }

    // garbage is not use
    bool ok = false;
    CHECK(runLimited("for int i in range(200000) { list<int> a = [1, 2, 3, 4, 5, 6, 7, 8] }\n"
                     "for int i in range(200) { str s = str.repeat(\"a\", 100000) + toStr(i) }", m, &ok) == TaipanStop::None);
    CHECK(ok);
    // endless recursion stays an ordinary, catchable error
    CHECK(runLimited("func f() { f() }\ntry { f() } catch e { }", l, &ok) == TaipanStop::None);
    CHECK(ok);
    // coroutines starting each other nest on the C++ stack
    runLimited("coroutine c() { start c() }\nstart c()", l);
    // recursion through native code is a script error well before the C++ stack ends
    CHECK(runLimited("bool caught = false\nlist<int> a = [1]\nfunc g() { a.forEach((int x) -> { g() }) }\n"
                     "try { g() } catch e { caught = true }\nif !caught { throw \"no error\" }", l, &ok) == TaipanStop::None);
    CHECK(ok);
    // malformed input to a library function is a script error, not a C++ exception
    CHECK(runLimited("try { any a = json.parse(\"\\\"\\\\uzzzz\\\"\") } catch e { }", l, &ok) == TaipanStop::None);
    CHECK(ok);

    TaipanLimits t;
    t.maxMillis = 20;
    CHECK(runLimited("while true { }", t) == TaipanStop::Time);

    // steps do not depend on the machine: the same script uses the same number
    int64_t used[2];
    for (int64_t& u : used) {
        TaipanState* s = taipan_create();
        taipan_set_limits(s, l);
        CHECK(taipan_load_string(s, "int n = 0\nfor int i in range(1000) { n += i }\n", "steps"));
        CHECK(taipan_run(s));
        u = taipan_steps_used(s);
        taipan_destroy(s);
    }
    CHECK(used[0] == used[1] && used[0] >= 1000 && used[0] < 5000);

    // a long function costs more than a short one
    int64_t cost[2];
    for (int i = 0; i < 2; i++) {
        TaipanState* s = taipan_create();
        taipan_set_limits(s, l);
        std::string body;
        for (int k = 0; k < (i ? 2000 : 1); k++) body += "x = x * 3 + 1\n";
        CHECK(taipan_load_string(s, ("int x = 0\nfunc f() {\n" + body + "}\nfor int i in range(100) { f() }\n").c_str(), "cost"));
        CHECK(taipan_run(s));
        cost[i] = taipan_steps_used(s);
        taipan_destroy(s);
    }
    CHECK(cost[1] > 20 * cost[0]);

    // two states do not share the random generator
    TaipanState* a = taipan_create();
    TaipanState* b = taipan_create();
    double seq[2];
    for (int i = 0; i < 2; i++) {
        CHECK(taipan_load_string(a, "math.seed(7)", "seed"));
        CHECK(taipan_run(a));
        if (i == 1) {
            CHECK(taipan_load_string(b, "math.seed(99)", "seed"));
            CHECK(taipan_run(b));
        }
        CHECK(taipan_load_string(a, "float r = math.random()", i ? "r1" : "r0"));
        CHECK(taipan_run(a));
        seq[i] = taipan_get_global(a, "r").asFloat();
    }
    CHECK(seq[0] == seq[1]);
    taipan_destroy(a);
    taipan_destroy(b);
}

// One coroutine out of budget must not cost the others their turn for good.
static void testLimitedCoroutines() {
    TaipanState* s = taipan_create();
    taipan_set_warnings(s, false);
    taipan_set_error_handler(s, [](const std::string&) {});
    TaipanLimits l;
    l.maxSteps = 10000;
    taipan_set_limits(s, l);
    CHECK(taipan_load_string(s, "int good = 0\ncoroutine bad() { wait(0.1)\n while true { } }\n"
                                "coroutine fine() { while true { wait(0.1)\n good += 1 } }\nstart bad()\nstart fine()\n", "co"));
    CHECK(taipan_run(s));
    for (int i = 0; i < 5; i++) {
        taipan_reset_budget(s);
        taipan_update(s, 0.11);
        CHECK((taipan_stop_reason(s) == TaipanStop::Steps) == (i == 0));
    }
    CHECK(taipan_get_global(s, "good").asInt() == 4);
    CHECK(taipan_coroutine_count(s) == 1);
    taipan_destroy(s);
}

static std::string repeated(const std::string& s, int n) {
    std::string r;
    for (int i = 0; i < n; i++) r += s;
    return r;
}

static bool compiles(const std::string& source) {
    TaipanState* s = taipan_create();
    taipan_set_warnings(s, false);
    taipan_set_error_handler(s, [](const std::string&) {});
    bool ok = taipan_load_string(s, source.c_str(), "deep");
    taipan_destroy(s);
    return ok;
}

static void testDeepSource() {
    const int n = 20000;
    CHECK(!compiles("int a = " + repeated("(", n) + "1" + repeated(")", n)));
    CHECK(!compiles("int a = 1" + repeated(" + 1", n)));
    CHECK(!compiles("int a = " + repeated("-", n) + "1"));
    CHECK(!compiles("any a = " + repeated("[", n) + repeated("]", n)));
    CHECK(!compiles("func f() -> any { return null }\nany a = f" + repeated("()", n)));
    CHECK(!compiles(repeated("{", n) + repeated("}", n)));
    CHECK(!compiles("int a = 0\nif a == 1 { }" + repeated(" else if a == 2 { }", n)));
    CHECK(!compiles(repeated("list<", n) + "int" + repeated(">", n) + " a = []"));
    CHECK(!compiles("any a = " + repeated("() -> ", n) + "1"));
    // chains hidden inside nesting add up
    std::string e = "1";
    for (int i = 0; i < 60; i++) e = "(" + e + repeated(" + 1", 60) + ")";
    CHECK(!compiles("int a = " + e));
    // right at the limits: must compile without overflowing the stack
    CHECK(compiles("int a = 1" + repeated(" + 1", 145)));
    CHECK(compiles("int a = " + repeated("(", 95) + "1" + repeated(")", 95)));
    CHECK(compiles(repeated("{", 95) + repeated("}", 95)));
    CHECK(compiles("int a = 0\nif a == 1 { }" + repeated(" else if a == 2 { }", 95)));
}

static void testDiskAccess() {
    writeFile("on_disk.tp", "int secret = 1\n");
    TaipanState* s = taipan_create();
    taipan_set_error_handler(s, [](const std::string&) {});
    taipan_set_script_root(s, ".");
    CHECK(taipan_load_file(s, "on_disk.tp"));
    taipan_destroy(s);

    s = taipan_create();
    taipan_set_error_handler(s, [](const std::string&) {});
    taipan_set_script_root(s, ".");
    taipan_set_disk_access(s, false);
    CHECK(!taipan_load_file(s, "on_disk.tp"));
    CHECK(!taipan_load_string(s, "import on_disk\n", "a"));
    taipan_set_file_reader(s, [](const std::string& path, std::string& out) {
        if (path.find("mine") == std::string::npos) return false;
        out = "int v = 5\n";
        return true;
    });
    CHECK(!taipan_load_string(s, "import on_disk\n", "b"));
    CHECK(taipan_load_string(s, "import mine\nint got = mine.v\n", "c"));
    CHECK(taipan_run(s));
    CHECK(taipan_get_global(s, "got").asInt() == 5);
    taipan_destroy(s);
}

int main() {
    testNumericFastPath();
    testHotReload();
    testInstances();
    testValueTypes();
    testBindings2();
    testBindings();
    testRuntimeError();
    testFileReader();
    testLimits();
    testLimitedCoroutines();
    testDeepSource();
    testDiskAccess();
    if (failures == 0) std::printf("api_test: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
