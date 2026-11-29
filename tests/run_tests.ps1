param(
    [switch]$Quick,
    [string]$Filter = ""
)

$ErrorActionPreference = "Continue"
$root = Split-Path -Parent $PSScriptRoot
$sbc = Join-Path $root "sbc.exe"
$tmp = Join-Path $PSScriptRoot "tmp"
New-Item -ItemType Directory -Force -Path $tmp | Out-Null

$script:PassedCount = 0
$script:SkippedCount = 0

function Should-RunTest([string]$name, [bool]$isLlvm = $false) {
    if ($isLlvm -and $Quick) {
        $script:SkippedCount++
        return $false
    }
    if ($Filter -ne "" -and $name -notlike "*$Filter*") {
        $script:SkippedCount++
        return $false
    }
    return $true
}

function Test-CompileError([string]$name, [string]$code, [string]$expectSubstr) {
    if (!(Should-RunTest $name)) { return }
    $sb = Join-Path $tmp "$name.sb"
    $exe = Join-Path $tmp "$name.exe"
    Set-Content -Path $sb -Value $code -Encoding UTF8
    $out = (& $sbc $sb -o $exe 2>&1) -join "`n"
    if ($LASTEXITCODE -eq 0) {
        throw "FAIL [$name]: expected compile error, but succeeded"
    }
    if (!$out.Contains($expectSubstr)) {
        throw "FAIL [$name]: expected '$expectSubstr' in error output, got:`n$out"
    }
    $script:PassedCount++
    Write-Host "PASS [compile-error] $name"
}

function Test-RunTrap([string]$name, [string]$code, [string]$expectSubstr, [switch]$Release) {
    if (!(Should-RunTest $name)) { return }
    $sb = Join-Path $tmp "$name.sb"
    $exe = Join-Path $tmp "$name.exe"
    Set-Content -Path $sb -Value $code -Encoding UTF8
    if ($Release) { $compOut = (& $sbc $sb -o $exe --release 2>&1) -join "`n" }
    else          { $compOut = (& $sbc $sb -o $exe 2>&1) -join "`n" }
    if ($LASTEXITCODE -ne 0) { throw "FAIL [$name]: failed to compile:`n$compOut" }
    $out = (& $exe 2>&1) -join "`n"
    if ($LASTEXITCODE -eq 0) {
        throw "FAIL [$name]: expected runtime trap, but exited with 0"
    }
    if (!$out.Contains($expectSubstr)) {
        throw "FAIL [$name]: expected '$expectSubstr' in panic output, got:`n$out"
    }
    $script:PassedCount++
    Write-Host "PASS [runtime-trap]  $name"
}

function Test-RunOk([string]$name, [string]$code, [string]$expected, [switch]$Release) {
    if (!(Should-RunTest $name)) { return }
    $sb = Join-Path $tmp "$name.sb"
    $exe = Join-Path $tmp "$name.exe"
    Set-Content -Path $sb -Value $code -Encoding UTF8
    if ($Release) { $compOut = (& $sbc $sb -o $exe --release 2>&1) -join "`n" }
    else          { $compOut = (& $sbc $sb -o $exe 2>&1) -join "`n" }
    if ($LASTEXITCODE -ne 0) { throw "FAIL [$name]: failed to compile:`n$compOut" }
    $out = ((& $exe) -join "`n").Replace("`r`n", "`n").Trim()
    if ($LASTEXITCODE -ne 0) { throw "FAIL [$name]: exited with code $LASTEXITCODE" }
    if ($out -ne $expected) {
        throw "FAIL [$name]: expected '$expected', got '$out'"
    }
    $script:PassedCount++
    Write-Host "PASS [run-ok]        $name"
}

# 1. Compile-time checks
Test-CompileError "lit_overflow_i32" "fn main() {`n var x = 3000000000`n}" "does not fit in 'i32'"
Test-CompileError "lit_overflow_u8"  "fn main() {`n var x: u8 = 300`n}"    "does not fit in 'u8'"
Test-CompileError "const_expr_ovf"   "fn main() {`n var x = 2000000000 * 2`n}" "does not fit in 'i32'"
Test-CompileError "stray_semicolon"  "fn main() {`n var x = 5;`n}"         "unexpected ';'"
Test-CompileError "unassigned_read"  "fn main() {`n var x: i32`n print(x)`n}" "before it is assigned"
Test-CompileError "branch_uninit"    "fn main() {`n var x: i32`n if true { x = 1 }`n print(x)`n}" "before it is assigned"
Test-CompileError "missing_return"   "fn f(a: i32): i32 {`n if a > 0 { return 1 }`n}`nfn main() {}" "missing return"
Test-CompileError "range_var_mut"    "fn main() {`n loop i in 0..5 { i = 3 }`n}" "loop variable"
Test-CompileError "implicit_conv"    "fn main() {`n var a: i32 = 1`n var b: i64 = a`n}" "type mismatch"
Test-CompileError "shadowing"        "fn main() {`n var x = 1`n if true { var x = 2 }`n}" "shadowing is not allowed"
Test-CompileError "arr_too_many"     "fn main() {`n var a[2]: i32 = [1, 2, 3]`n}" "only holds 2"
Test-CompileError "arr_oob_const"    "fn main() {`n var a[3]: i32 = [1, 2, 3]`n print(a[3])`n}" "out of bounds"
Test-CompileError "arr_neg_const"    "fn main() {`n var a[3]: i32 = [1, 2, 3]`n print(a[-1])`n}" "cannot be negative"
Test-CompileError "slice_bad_range"  "fn main() {`n var a[4]: i32 = [1, 2, 3, 4]`n var s[]: i32 = a[3..2]`n}" "lower bound (3) > upper bound (2)"
Test-CompileError "null_no_type"     "fn main() {`n var p = null`n}" "'null' requires an explicit pointer type"
Test-CompileError "deref_non_ptr"    "fn main() {`n var x = 5`n print(*x)`n}" "cannot dereference non-pointer"
Test-CompileError "ptr_type_mismatch" "fn main() {`n var x: i32 = 1`n var p: *i64 = &x`n}" "type mismatch"
Test-CompileError "struct_bad_field" "struct P { x: i32 }`nfn main() {`n var p = P { z: 1 }`n}" "no field named 'z'"
Test-CompileError "struct_dup_init"  "struct P { x: i32 }`nfn main() {`n var p = P { x: 1, x: 2 }`n}" "duplicate initializer"
Test-CompileError "struct_recursive" "struct Bad { b: Bad }`nfn main() {}" "recursive struct"

# 2. Runtime traps in debug mode
Test-RunTrap "add_overflow_i32" "fn main() {`n var x: i32 = 2147483647`n x += 1`n print(x)`n}" "integer addition overflow"
Test-RunTrap "sub_overflow_u32" "fn main() {`n var x: u32 = 0`n x -= 1`n print(x)`n}" "integer subtraction overflow"
Test-RunTrap "narrow_conv_trap" "fn main() {`n var x: i64 = 500`n var y = i8(x)`n print(y)`n}" "conversion out of range"
Test-RunTrap "div_by_zero_rel"  "fn main() {`n var z = 0`n print(10 / z)`n}" "division by zero" -Release
Test-RunTrap "arr_oob_runtime"  "fn main() {`n var a[3]: i32 = [1, 2, 3]`n var i = 3`n print(a[i])`n}" "index out of bounds" -Release
Test-RunTrap "arr_neg_runtime"  "fn main() {`n var a[3]: i32 = [1, 2, 3]`n var i = -1`n print(a[i])`n}" "index out of bounds" -Release
Test-RunTrap "slice_oob_rt"     "fn main() {`n var a[3]: i32 = [1, 2, 3]`n var h = 5`n var s = a[1..h]`n print(len(s))`n}" "slice upper bound > length" -Release
Test-RunTrap "null_deref_trap"  "fn main() {`n var p: *i32 = null`n print(*p)`n}" "null pointer dereference"
Test-RunTrap "null_index_trap"  "fn main() {`n var p: *i32 = null`n print(p[0])`n}" "null pointer dereference"
Test-RunTrap "null_field_trap"  "struct P { x: i32 }`nfn main() {`n var p: *P = null`n print(p.x)`n}" "null pointer dereference"

# 3. Release mode wraps on overflow, and +% always wraps in debug mode
Test-RunOk "release_wraps" "fn main() {`n var x: i32 = 2147483647`n x += 1`n print(x)`n}" "-2147483648" -Release
Test-RunOk "wrap_op_debug" "fn main() {`n var x: i32 = 2147483647`n x +%= 1`n print(x)`n}" "-2147483648"

# 4. Edge case: -2147483648 literal and labeled break/continue
Test-RunOk "min_i32_and_labels" @"
fn main() {
    var m: i32 = -2147483648
    print(m)
    var found = 0
    outer: loop y in 0..5 {
        loop x in 0..5 {
            if x * y == 6 {
                found = x * 10 + y
                break outer
            }
        }
    }
    print(found)
}
"@ "-2147483648`n32"

# 5. Arrays, partial zero-fill, slices, len(), and collection loops
Test-RunOk "arrays_and_slices" @"
const N = 5

fn sum(s[]: i32): i32 {
    var total = 0
    loop x in s {
        total += x
    }
    return total
}

fn dot(a[3]: i32, b[3]: i32): i32 {
    var d = 0
    loop i in 0..3 {
        d += a[i] * b[i]
    }
    return d
}

fn main() {
    var arr[N]: i32 = [10, 20, 30]
    print(arr[0])
    print(arr[3])
    arr[4] = 50
    arr[1] += 5
    print(sum(arr))

    var sub[]: i32 = arr[1..4]
    print(len(sub))
    print(sum(sub))

    var v1 = [1, 2, 3]
    var v2 = [4, 5, 6]
    print(dot(v1, v2))

    var acc: i64 = 0
    loop i, v in arr[..3] {
        acc += i * 100 + i64(v)
    }
    print(acc)
}
"@ "10`n0`n115`n3`n55`n32`n365"

# 6. Pointers: &x, *p, **pp, null, pointer arithmetic (p + i, p - q, p += i), p[i], p[lo..hi]
Test-RunOk "pointers_full" @"
fn swap(a: *i32, b: *i32) {
    var t = *a
    *a = *b
    *b = t
}

fn fill_via_ptr(p: *i32, n: i32) {
    loop i in 0..n {
        p[i] = (i + 1) * 10
    }
}

fn main() {
    var x: i32
    var p: *i32 = null
    print(p == null)
    p = &x
    print(p != null)
    *p = 42
    *p += 8
    print(x)

    var pp: **i32 = &p
    **pp = 99
    print(x)

    var arr[5]: i32 = []
    fill_via_ptr(&arr[0], 5)
    swap(&arr[0], &arr[4])
    print(arr[0])
    print(arr[4])

    var q: *i32 = &arr[0]
    var r: *i32 = q + 3
    print(*r)
    print(r - q)
    r -= 2
    print(*r)

    var s[]: i32 = q[1..4]
    var sum = 0
    loop v in s {
        sum += v
    }
    print(sum)
}
"@ "true`ntrue`n50`n99`n50`n10`n40`n3`n20`n90"

# 7. Structs: nested structs, array fields, auto-deref ptr.field, arrays of structs, linked nodes
Test-RunOk "structs_full" @"
struct Vec2 {
    x: i32
    y: i32
}

struct Particle {
    pos: Vec2
    vel[2]: i32
    active: bool
}

struct Node {
    val: i32
    next: *Node
}

fn move_particle(p: *Particle, dt: i32) {
    p.pos.x += p.vel[0] * dt
    p.pos.y += p.vel[1] * dt
}

fn sum_list(head: *Node): i32 {
    var total = 0
    var cur: *Node = head
    loop cur != null {
        total += cur.val
        cur = cur.next
    }
    return total
}

fn main() {
    var p = Particle {
        pos: Vec2 { x: 10, y: 20 },
        vel: [3, -2],
        active: true,
    }
    move_particle(&p, 4)
    print(p.pos.x)
    print(p.pos.y)
    print(p.active)

    // Partial initialization zero-fills omitted fields
    var v = Vec2 { x: 7 }
    print(v.x)
    print(v.y)

    // Array of structs + collection loop
    var pts[3]: Vec2 = [
        Vec2 { x: 1, y: 2 },
        Vec2 { x: 3, y: 4 },
        Vec2 { x: 5, y: 6 },
    ]
    pts[1].x += 10
    var sx = 0
    loop item in pts {
        sx += item.x
    }
    print(sx)

    // Linked list via self-referential *Node pointer
    var n3 = Node { val: 30, next: null }
    var n2 = Node { val: 20, next: &n3 }
    var n1 = Node { val: 10, next: &n2 }
    print(sum_list(&n1))
}
"@ "22`n12`ntrue`n7`n0`n19`n60"

# 8. Floating-point f32 and f64: SSE2 arithmetic, comparisons, conversions, arrays, structs
Test-RunOk "floats_f32_f64" @"
const PI = 3.141592653589793

struct Circle {
    r: f64
}

fn circle_area(c: *Circle): f64 {
    return PI * c.r * c.r
}

fn main() {
    var a = 2.5
    var b: f64 = 1.25
    a += b
    print(a)
    print(-a)
    print(a > 3.0)
    print(a < 2.0)

    var f: f32 = 0.5
    f *= 3.0
    print(f)

    var n = i32(3.9)
    print(n)
    var d = f64(n) + 0.5
    print(d)

    var c = Circle { r: 2.0 }
    print(circle_area(&c))

    var vals[3]: f64 = [1.5, 2.5, 3.0]
    var sum = 0.0
    loop v in vals {
        sum += v
    }
    print(sum)
}
"@ "3.75`n-3.75`ntrue`nfalse`n1.5`n3`n3.5`n12.566371`n7.0"

# 9. Phase 4 optimizations: register allocation (RBX, R12..R15), branch fusion, immediate ops, fast indexing
Test-RunOk "phase4_reg_alloc_and_opt" @"
fn helper(x: i64, y: i64): i64 {
    var a = x + 10
    var b = y * 2
    var c = a - b
    var d = c ^ 0x55
    var e = (d << 2) >> 1
    return e + a + b
}

fn fib_iter(n: i32): i64 {
    var a: i64 = 0
    var b: i64 = 1
    loop i in 0..n {
        var next = a + b
        a = b
        b = next
    }
    return a
}

fn main() {
    // 8 active local variables across nested loops and function calls
    // (5 promoted to RBX, R12..R15 + 3 on stack, plus 1 address-taken variable)
    var v1: i64 = 1
    var v2: i64 = 2
    var v3: i64 = 3
    var v4: i64 = 4
    var v5: i64 = 5
    var v6: i64 = 6
    var v7: i64 = 7
    var pinned: i64 = 100
    var p: *i64 = &pinned

    var acc: i64 = 0
    loop i in 0..10 {
        loop j in 0..5 {
            if !(i == 9 && j == 4) && (i < 5 || j >= 2) {
                acc += helper(v1 + i64(i), v2 + i64(j))
            }
            v1 += 1
            v2 += 2
            v3 +%= 3
            v4 -= 1
            v5 ^= 1
            v6 += 1
            v7 += 1
        }
    }
    *p += v6 + v7
    print(acc)
    print(v1)
    print(v3)
    print(v4)
    print(pinned)
    print(fib_iter(20))
}
"@ "-564`n51`n153`n-46`n213`n6765"

# 10. Phase 5: Multi-file imports & Windows DLL FFI (extern fn)
Test-CompileError "import_missing"    "import `"no_such_module_xyz.sb`"`nfn main() {}" "cannot open imported module"
Test-CompileError "extern_with_body"  "extern `"kernel32.dll`" fn Foo() {}`nfn main() {}" "cannot have a body"
Test-CompileError "extern_slice_param" "extern `"kernel32.dll`" fn Foo(s[]: i32)`nfn main() {}" "cannot have type '[]i32' by value"

Test-RunOk "extern_win32_and_msvcrt" @"
extern "kernel32.dll" fn GetCurrentProcessId(): u32
extern "kernel32.dll" fn GetTickCount64(): u64

extern "msvcrt.dll" {
    fn abs(x: i32): i32
    fn sqrt(x: f64): f64
    fn pow(x: f64, y: f64): f64
    fn strlen(s: *u8): usize
    fn strcmp(a: *u8, b: *u8): i32
}

fn main() {
    var pid = GetCurrentProcessId()
    var ticks = GetTickCount64()
    print(pid > u32(0))
    print(ticks > u64(0))
    print(abs(-42))
    print(sqrt(2.0))
    print(pow(3.0, 4.0))
    print(strlen("Antimony"))
    print(strcmp("abc", "abc") == 0)
    print(strcmp("abc", "abd") < 0)
}
"@ "true`ntrue`n42`n1.414214`n81.0`n8`ntrue`ntrue"

# Multi-file diamond/circular import test
Set-Content -Path (Join-Path $tmp "mod_math.sb") -Value @"
import "mod_geom.sb"

const SCALE = 10

extern "msvcrt.dll" fn abs(x: i32): i32

fn scaled_abs(v: i32): i32 {
    return abs(v) * SCALE
}
"@ -Encoding UTF8

Set-Content -Path (Join-Path $tmp "mod_geom.sb") -Value @"
import "mod_math"

struct Box {
    w: i32
    h: i32
}

extern "msvcrt.dll" fn abs(x: i32): i32

fn box_area(b: *Box): i32 {
    return abs(b.w) * abs(b.h)
}
"@ -Encoding UTF8

Test-RunOk "multi_file_imports" @"
import "mod_math.sb"
import "mod_geom.sb"

fn main() {
    var b = Box { w: -6, h: 7 }
    print(box_area(&b))
    print(scaled_abs(-9))
}
"@ "42`n90"

# 11. Phase 6: Enums & Pattern Matching (enum & match)
Test-CompileError "enum_empty"           "enum E {}`nfn main() {}" "must have at least one variant"
Test-CompileError "enum_dup_variant"     "enum E { A, B, A }`nfn main() {}" "duplicate variant 'A'"
Test-CompileError "enum_dup_discrim"     "enum E { A = 1, B = 1 }`nfn main() {}" "duplicate discriminant value 1"
Test-CompileError "enum_no_variant"      "enum E { A, B }`nfn main() { var x = E.C }" "has no variant named 'C'"
Test-CompileError "enum_assign_variant"  "enum E { A, B }`nfn main() { E.A = E.B }" "cannot assign to constant or enum variant"
Test-CompileError "match_non_exhaustive_enum" @"
enum Color { Red, Green, Blue }
fn main() {
    var c = Color.Red
    match c {
        Color.Red { print(1) }
        Color.Green { print(2) }
    }
}
"@ "variant 'Color.Blue' is not covered"
Test-CompileError "match_non_exhaustive_int" @"
fn main() {
    var x = 10
    match x {
        1 { print(1) }
        2 { print(2) }
    }
}
"@ "non-exhaustive 'match' on integer type 'i32'"
Test-CompileError "match_dup_pattern" @"
enum Color { Red, Green }
fn main() {
    var c = Color.Red
    match c {
        Color.Red { print(1) }
        Color.Red, Color.Green { print(2) }
    }
}
"@ "duplicate match pattern"
Test-CompileError "match_unreachable_else" @"
enum Color { Red, Green }
fn main() {
    var c = Color.Red
    match c {
        Color.Red { print(1) }
        Color.Green { print(2) }
        else { print(3) }
    }
}
"@ "unreachable 'else' arm"
Test-CompileError "match_uninit_arm" @"
enum Color { Red, Green }
fn main() {
    var c = Color.Red
    var y: i32
    match c {
        Color.Red { y = 10 }
        Color.Green { print(0) }
    }
    print(y)
}
"@ "variable 'y' may be read before it is assigned"

Test-RunOk "enums_and_match" @"
const BASE_CODE = 100

enum Status {
    Idle
    Running
    Paused = 10
    Done
    Error = BASE_CODE + 5
}

struct Task {
    id: i32
    state: Status
}

fn describe_status(s: Status): i32 {
    match s {
        Status.Idle {
            return 0
        }
        Status.Running, Status.Paused {
            return 1
        }
        Status.Done {
            return 2
        }
        Status.Error {
            return -1
        }
    }
}

fn classify_code(x: i32): i32 {
    var out: i32
    match x {
        0 {
            out = 10
        }
        1, 2, 3 {
            out = 20
        }
        else {
            out = 99
        }
    }
    return out
}

fn main() {
    var s = Status.Idle
    print(i32(s))
    print(i32(Status.Running))
    print(i32(Status.Paused))
    print(i32(Status.Done))
    print(i32(Status.Error))

    var states[5]: Status = [
        Status.Idle,
        Status.Running,
        Status.Paused,
        Status.Done,
        Status.Error
    ]
    var sum = 0
    loop st in states {
        sum += describe_status(st)
    }
    print(sum)

    var t = Task { id: 7, state: Status.Paused }
    if t.state == Status.Paused && t.state != Status.Done {
        t.state = Status.Done
    }
    print(describe_status(t.state))

    print(classify_code(0))
    print(classify_code(2))
    print(classify_code(42))

    var flag = true
    match flag {
        true { print(111) }
        false { print(222) }
    }
}
"@ "0`n1`n10`n11`n105`n3`n2`n10`n20`n99`n111"

# 12. Phase 7: defer, sizeof/alignof, ptr_cast, and std/ library
Test-CompileError "defer_return" "fn main() { defer return }" "'return' is not allowed inside a 'defer'"
Test-CompileError "defer_break"  "fn main() { loop { defer break } }" "'break' is not allowed inside a 'defer'"
Test-CompileError "defer_nested" "fn main() { defer { defer print(1) } }" "cannot nest 'defer'"
Test-CompileError "ptr_cast_bad" "fn main() { var x = ptr_cast(i32, 0) }" "first argument to 'ptr_cast' must be a pointer type"

Test-RunOk "defer_lifo_and_loops" @"
var log_val: i64 = 0

fn record(d: i64) {
    log_val = log_val * 10 + d
}

fn early_return(x: i32): i32 {
    var ret = 100
    defer record(1)
    defer {
        record(2)
        ret = 999
    }
    if x > 0 {
        defer record(3)
        return ret + x
    }
    defer record(4)
    return ret
}

fn main() {
    var r = early_return(5)
    print(r)
    print(log_val)

    log_val = 0
    loop i in 0..4 {
        defer record(i64(i + 1))
        if i == 1 {
            continue
        }
        if i == 2 {
            break
        }
        record(9)
    }
    print(log_val)
}
"@ "105`n321`n9123"

Test-RunOk "sizeof_alignof_ptrcast_and_std" @"
import "std/mem.sb"
import "std/io.sb"
import "std/time.sb"
import "std/str.sb"

struct Header {
    tag: u8
    id: i32
    val: i64
}

fn main() {
    print(sizeof(u8))
    print(sizeof(i32))
    print(sizeof(f64))
    print(sizeof(*Header))
    print(sizeof(Header))
    print(alignof(Header))

    var arr[4]: i32 = [1, 2, 3, 4]
    print(sizeof(arr))

    // Heap allocation + ptr_cast + defer free_mem
    var raw = alloc(sizeof(Header))
    defer free_mem(raw)
    var h = ptr_cast(*Header, raw)
    h.tag = 7
    h.id  = 42
    h.val = 123456789
    print(h.tag)
    print(h.id)
    print(h.val)
    print(usize(h) == usize(raw))

    // Arena allocator
    var arena: Arena
    arena_init(&arena, 1024)
    defer arena_free(&arena)
    var p1 = ptr_cast(*i64, arena_alloc(&arena, sizeof(i64), alignof(i64)))
    var p2 = ptr_cast(*i64, arena_alloc(&arena, sizeof(i64), alignof(i64)))
    *p1 = 111
    *p2 = 222
    print(*p1 + *p2)

    // std/str.sb
    print(cstr_len("Antimony"))
    print(cstr_eq("sb", "sb"))
    var digits[5]: u8 = [45, 52, 50, 48, 49]
    print(parse_i64(digits))

    // std/time.sb
    var t0 = perf_counter()
    var t1 = perf_counter()
    print(t1 >= t0)
    print(perf_freq() > 0)

    // std/io.sb
    var path: *u8 = "tests/tmp/std_io_test.bin"
    var payload[4]: u8 = [65, 66, 67, 68]
    print(write_file_bytes(path, payload))
    print(file_size(path))
    var read_buf[4]: u8
    print(read_file_into(path, read_buf))
    print(read_buf[0])
    print(read_buf[3])
    print(delete_file(path))
}
"@ "1`n4`n8`n8`n16`n8`n16`n7`n42`n123456789`ntrue`n333`n8`ntrue`n-4201`ntrue`ntrue`ntrue`n4`n4`n65`n68`ntrue"

# 13. Phase 8: Methods on Structs & Enums (fn (self: *T) / fn (self: T))
Test-CompileError "method_on_prim"   "fn (x: i32) foo() {}`nfn main() {}" "methods can only be defined on struct or enum types"
Test-CompileError "method_field_dup" "struct S { x: i32 }`nfn (s: *S) x() {}`nfn main() {}" "method 'x' conflicts with field 'S.x'"
Test-CompileError "method_unknown"   "struct S { x: i32 }`nfn main() { var s = S { x: 1 }`ns.nope() }" "type 'S' has no method named 'nope'"
Test-CompileError "method_lit_ptr"   "struct S { x: i32 }`nfn (s: *S) inc() { s.x += 1 }`nfn main() { (S { x: 1 }).inc() }" "cannot call pointer-receiver method 'S.inc' on non-addressable 'S' value"
Test-CompileError "method_val_mut"   "struct S { x: i32 }`nfn (s: S) bad() { s.x = 2 }`nfn main() {}" "cannot mutate or take address of read-only parameter 's'"

Test-RunOk "methods_struct_and_enum" @"
import "std/mem.sb"

enum State {
    Idle
    Running
    Done
}

fn (s: State) weight(): i32 {
    match s {
        State.Idle    { return 1 }
        State.Running { return 10 }
        State.Done    { return 100 }
    }
}

fn (s: *State) advance() {
    match *s {
        State.Idle    { *s = State.Running }
        State.Running { *s = State.Done }
        State.Done    { *s = State.Idle }
    }
}

struct Vec2 {
    x: i32
    y: i32
}

struct Entity {
    id: i32
    pos: Vec2
}

fn (v: *Vec2) translate(dx: i32, dy: i32) {
    v.x += dx
    v.y += dy
}

fn (v: *Vec2) add_xy(dx: i32, dy: i32): *Vec2 {
    v.x += dx
    v.y += dy
    return v
}

fn (v: Vec2) length_sq(): i32 {
    return v.x * v.x + v.y * v.y
}

fn (v: Vec2) dot(other: Vec2): i32 {
    return v.x * other.x + v.y * other.y
}

fn main() {
    var v = Vec2 { x: 3, y: 4 }
    print(v.length_sq())

    // Auto-reference value `v` to `*Vec2`
    v.translate(1, -2)
    print(v.x)
    print(v.y)

    // Auto-dereference pointer `pv` to `Vec2`
    var pv: *Vec2 = &v
    print(pv.length_sq())
    pv.translate(2, 1)
    print(v.x)
    print(v.y)

    // Chained method calls returning `*Vec2`
    v.add_xy(4, 3).add_xy(10, 20)
    print(v.x)
    print(v.y)

    // Struct value argument to method
    var w = Vec2 { x: 2, y: 3 }
    print(v.dot(w))

    // Nested field and array element method calls
    var e = Entity { id: 1, pos: Vec2 { x: 10, y: 20 } }
    e.pos.translate(5, 6)
    print(e.pos.x)
    print(e.pos.y)

    var arr[2]: Vec2 = [Vec2 { x: 1, y: 2 }, Vec2 { x: 7, y: 8 }]
    arr[1].translate(3, 2)
    print(arr[1].length_sq())

    // Enum methods (on variants, values, and pointers)
    var st = State.Idle
    print(st.weight())
    st.advance()
    print(st.weight())
    st.advance()
    print(st.weight())
    print(State.Running.weight())

    // Arena methods from std/mem.sb (including uninitialized struct receiver init)
    var arena: Arena
    arena.init(512)
    defer arena.free()
    var p = ptr_cast(*i32, arena.alloc(sizeof(i32), alignof(i32)))
    *p = 777
    print(*p)
}
"@ "25`n4`n2`n20`n6`n3`n20`n26`n118`n15`n26`n200`n1`n10`n100`n10`n777"

# 14. Phase 9: Value Returns (struct, str, []T), str Parameters/Fields, and str Indexing/Slicing/Equality
Test-CompileError "str_index_oob_const"  "fn main() { var b = `"abc`"[3] }" "string index 3 out of bounds"
Test-CompileError "str_slice_oob_const"  "fn main() { var s = `"abc`"[0..4] }" "slice upper bound 4 exceeds string length 3"
Test-CompileError "str_index_mutate"     "fn main() { var s = `"abc`"`ns[0] = 65 }" "cannot mutate or take address of byte in immutable 'str'"
Test-CompileError "ret_local_slice"      "fn bad(): []i32 { var a[3]: i32 = [1, 2, 3]`nreturn a[0..2] }`nfn main() {}" "cannot return slice of local variable 'a'"
Test-CompileError "ret_fixed_array"      "fn bad(): [3]i32 { var a[3]: i32 = [1, 2, 3]`nreturn a }`nfn main() {}" "returning fixed-size array '[3]i32' by value is not allowed"

Test-RunTrap "str_index_oob_runtime" @"
fn get_ch(s: str, i: i64): u8 {
    return s[i]
}
fn main() {
    print(get_ch("hello", 5))
}
"@ "index out of bounds"

Test-RunTrap "str_slice_oob_runtime" @"
fn sub(s: str, a: i64, b: i64): str {
    return s[a..b]
}
fn main() {
    print(sub("hello", 2, 6))
}
"@ "slice upper bound > length"

Test-RunOk "phase9_value_returns_and_strings" @"
import "std/str.sb"

struct Vec3 {
    x: i32
    y: i32
    z: i32
}

fn make_vec3(x: i32, y: i32, z: i32): Vec3 {
    return Vec3 { x: x, y: y, z: z }
}

fn (a: Vec3) add(b: Vec3): Vec3 {
    return Vec3 { x: a.x + b.x, y: a.y + b.y, z: a.z + b.z }
}

fn (a: Vec3) scale_with_defer(k: i32, trace: *i32): Vec3 {
    defer { *trace += 100 }
    return Vec3 { x: a.x * k, y: a.y * k, z: a.z * k }
}

fn (a: Vec3) sum(): i32 {
    return a.x + a.y + a.z
}

struct Token {
    lexeme: str
    digits: []i32
    line: i32
}

fn make_token(src: str, lo: i64, hi: i64, nums[]: i32, ln: i32): Token {
    return Token {
        lexeme: src[lo..hi],
        digits: nums[1..3],
        line: ln
    }
}

fn tail_slice(s[]: i32, start: i64): []i32 {
    return s[start..]
}

fn choose_greeting(flag: bool, s: str): str {
    defer {
        // verify defer preserves (RAX=ptr, RDX=len) on str return
        var dummy = 1 + 2
        if dummy == 0 { print(dummy) }
    }
    if flag {
        return s[0..5]
    }
    return s[6..14]
}

fn main() {
    // 1. Struct return by value + chained value-returning methods + field access on call
    var v1 = make_vec3(1, 2, 3)
    var v2 = make_vec3(10, 20, 30)
    var v3 = v1.add(v2).add(make_vec3(100, 200, 300))
    print(v3.x)
    print(v3.y)
    print(v3.z)
    print(make_vec3(7, 8, 9).y)
    print(v1.add(v2).sum())

    // Self-assignment with value return + defer on struct return
    var trace = 5
    v1 = v1.scale_with_defer(4, &trace)
    print(v1.x)
    print(v1.y)
    print(v1.z)
    print(trace)

    // 2. str parameters, str returns, str slicing, str indexing, str equality, loop over str
    var msg = "hello Antimony!"
    print(choose_greeting(true, msg))
    print(choose_greeting(false, msg))
    print(msg[0])
    print(msg[6])
    print(msg[0..5] == "hello")
    print(msg[6..14] == "Antimony")
    print(msg[0..5] != "world")

    var ascii_sum: i64 = 0
    loop i, ch in "ABC" {
        ascii_sum += i * 100 + i64(ch)
    }
    print(ascii_sum)

    // 3. Struct with str and []i32 fields + returning []i32 slice by value
    var arr[4]: i32 = [10, 20, 30, 40]
    var tok = make_token("fn main()", 3, 7, arr, 42)
    print(tok.lexeme)
    print(tok.lexeme == "main")
    print(len(tok.digits))
    print(tok.digits[0])
    print(tok.digits[1])
    print(tok.line)

    var sub[] = tail_slice(arr, 2)
    print(len(sub))
    print(sub[0])
    print(sub[1])

    // 4. std/str.sb rich str utilities
    print(str_starts_with("antimony.sb", "anti"))
    print(str_ends_with("antimony.sb", ".sb"))
    print(str_trim("   fast systems   "))
    print(str_find_byte("a:b:c", 58))
    print(str_parse_i64("  -98765  "))
}
"@ "111`n222`n333`n8`n66`n4`n8`n12`n105`nhello`nAntimony`n104`n65`ntrue`ntrue`ntrue`n498`nmain`ntrue`n2`n20`n30`n42`n2`n30`n40`ntrue`ntrue`nfast systems`n1`n-98765"

# 15. Phase 10: match on str, str([]u8) views, StringBuilder, std/os.sb
Test-CompileError "match_str_no_else"   "fn main() { var s = `"a`"`nmatch s {`n`"a`" { print(1) }`n} }" "non-exhaustive 'match' on 'str': an 'else' branch is required"
Test-CompileError "match_str_dup"       "fn main() { var s = `"a`"`nmatch s {`n`"a`" { print(1) }`n`"b`", `"a`" { print(2) }`nelse { print(3) }`n} }" "duplicate match pattern"
Test-CompileError "match_str_nonlit"    "fn main() { var s = `"a`"`nvar t = `"b`"`nmatch s {`nt { print(1) }`nelse { print(2) }`n} }" "string match pattern must be a string literal"
Test-CompileError "str_conv_bad"        "fn main() { var a[3]: i32 = [1, 2, 3]`nvar s = str(a) }" "cannot convert '[3]i32' to 'str'"

Test-RunOk "phase10_strings_and_os" @"
import "std/str.sb"
import "std/os.sb"
import "std/io.sb"

fn command_id(cmd: str): i32 {
    match cmd {
        "build", "b" {
            return 1
        }
        "run", "r" {
            return 2
        }
        "" {
            return 3
        }
        else {
            return 0
        }
    }
}

fn main() {
    // 1. match on str
    print(command_id("build"))
    print(command_id("b"))
    print(command_id("run"))
    print(command_id("r"))
    print(command_id(""))
    print(command_id("test"))
    print(command_id("buil"))

    // 2. zero-copy str views over byte arrays/slices
    var bytes[5]: u8 = [72, 101, 108, 108, 111]
    var view = str(bytes)
    print(view)
    print(view == "Hello")
    print(str(bytes[1..4]))
    print(len(str(bytes[2..])))

    // 3. StringBuilder
    var sb: StringBuilder
    sb.init(4)
    defer sb.free()
    sb.append("value=")
    sb.append_i64(-1234567)
    sb.append_byte(59)
    sb.append(" ok")
    loop i in 0..20 {
        sb.append_byte(u8(97 + i % 26))
    }
    print(sb.as_str())
    print(i64(sb.len))
    print(sb.as_str()[0..6] == "value=")
    sb.clear()
    sb.append_i64(0)
    sb.append_i64(9223372036854775807)
    print(sb.as_str())

    // 4. C string <-> str interop
    print(cstr_to_str(sb.cstr()) == sb.as_str())
    print(len(str_from_ptr(ptr_cast(*u8, "abcdef"), 3)))

    // 5. command-line parsing helpers (deterministic input)
    var line = "prog.exe  build \"C:\\My Dir\\a.sb\" -o out.exe"
    print(parse_arg_count(line))
    print(parse_arg_at(line, 0))
    print(parse_arg_at(line, 1))
    print(parse_arg_at(line, 2))
    print(parse_arg_at(line, 4))
    print(parse_arg_at(line, 9) == "")
    print(arg_count() >= 1)

    // 6. raw stdout/stderr and file I/O with str
    print_raw("raw-")
    print_raw("output\n")
    eprint("this goes to stderr")
    var path = "phase10_tmp.txt"
    print(write_file_str(path, "Antimony str file"))
    print(file_size(path))
    print(delete_file(path))

    // 7. environment variables
    var envbuf[260]: u8
    print(len(getenv_into("SystemRoot", envbuf)) > 0)
    print(getenv_into("ANTIMONY_SURELY_UNSET_VAR_42", envbuf) == "")
}
"@ "1`n1`n2`n2`n3`n0`n0`nHello`ntrue`nell`n3`nvalue=-1234567; okabcdefghijklmnopqrst`n38`ntrue`n09223372036854775807`ntrue`n3`n5`nprog.exe`nbuild`nC:\My Dir\a.sb`nout.exe`ntrue`ntrue`nraw-output`ntrue`n17`ntrue`ntrue`ntrue"

# 19. Phase 11: Optimizing / LLVM backend (--llvm / -O3 and --emit-llvm)
function Test-RunLlvm([string]$name, [string]$code, [string]$expected) {
    if (!(Should-RunTest $name $true)) { return }
    $sb = Join-Path $tmp "$name.sb"
    $exe = Join-Path $tmp "$name.exe"
    $ll = Join-Path $tmp "$name.ll"
    Set-Content -Path $sb -Value $code -Encoding UTF8
    $null = & $sbc $sb -o $ll --emit-llvm 2>&1
    if ($LASTEXITCODE -ne 0 -or !(Test-Path $ll)) { throw "FAIL [$name]: failed --emit-llvm" }
    $llText = Get-Content -Path $ll -Raw
    if ($llText -notmatch 'target triple\s*=' -or $llText -notmatch 'define\s+.*@sb_fn_main\s*\(' -or $llText -notmatch '\balloca\b') {
        throw "FAIL [$name]: --emit-llvm did not emit genuine LLVM IR"
    }
    if ($llText -match '#include\s*<') {
        throw "FAIL [$name]: --emit-llvm emitted C code instead of LLVM IR"
    }
    $optOut = (& $sbc $sb -o $exe --llvm 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0) { throw "FAIL [$name]: failed to compile with --llvm:`n$optOut" }
    $out = ((& $exe) -join "`n").Replace("`r`n", "`n").Trim()
    if ($LASTEXITCODE -ne 0) { throw "FAIL [$name]: exited with code $LASTEXITCODE" }
    if ($out -ne $expected) {
        throw "FAIL [$name]: expected '$expected', got '$out'"
    }
    $script:PassedCount++
    Write-Host "PASS [llvm-O3]       $name"
}

Test-RunLlvm "phase11_llvm_opt_backend" @"
import "std/str"

struct Pair {
    a: i64
    b: i64
}

fn make_pair(a: i64, b: i64): Pair {
    return Pair { a: a, b: b }
}

fn (self: Pair) sum(): i64 {
    return self.a + self.b
}

fn fib(n: i32): i32 {
    if n < 2 { return n }
    return fib(n - 1) + fib(n - 2)
}

fn main() {
    var p = make_pair(40, 2)
    print(p.sum())
    print(fib(15))

    var sb: StringBuilder
    sb.init(8)
    defer sb.free()
    sb.append("llvm=")
    sb.append_i64(p.sum())
    print(sb.as_str())
}
"@ "42`n610`nllvm=42"

# 20. Phase 12: Tagged Unions (Payload Enums), Pattern-Matching Destructuring, and `?` Operator
Test-CompileError "tagged_enum_missing_payload" @"
enum Opt { Some(i32), None }
fn main() {
    var x: Opt = Opt.Some
}
"@ "requires a payload of type"

Test-CompileError "tagged_enum_unwanted_payload" @"
enum Opt { Some(i32), None }
fn main() {
    var x: Opt = Opt.None(1)
}
"@ "does not take a payload"

Test-CompileError "inferred_enum_no_expected" @"
enum Opt { Some(i32), None }
fn main() {
    var x = .None
}
"@ "requires a known enum type context"

Test-CompileError "match_multi_payload_binding" @"
enum Msg { A(i32), B(i32), C }
fn main() {
    var m = Msg.A(1)
    match m {
        Msg.A(x), Msg.B(x) { print(x) }
        Msg.C {}
    }
}
"@ "cannot combine payload-binding pattern"

Test-CompileError "try_outside_result_fn" @"
enum Res { Ok(i32), Err(str) }
fn fail(): Res { return .Err("bad") }
fn main() {
    var x = fail()?
    print(x)
}
"@ "enclosing function must return a compatible 'Result' or 'Option' enum"

Test-CompileError "try_err_type_mismatch" @"
enum ResA { Ok(i32), Err(i32) }
enum ResB { Ok(i32), Err(str) }
fn a(): ResA { return .Err(404) }
fn b(): ResB {
    var v = a()?
    return .Ok(v)
}
fn main() {}
"@ "cannot propagate 'ResA.Err' via '?'"

$phase12_code = @"
struct Point {
    x: i32
    y: i32
}

enum Shape {
    Circle(i32),
    Rect(Point),
    Label(str),
    Empty
}

enum OptionI32 {
    Some(i32),
    None
}

enum ParseRes {
    Ok(i32),
    Err(str)
}

enum PointRes {
    Ok(Point),
    Err(str)
}

fn (self: Shape) describe(): i32 {
    match self {
        .Circle(r) { return r * r }
        Shape.Rect(pt) { return pt.x + pt.y }
        .Label(s) { return i32(len(s)) }
        .Empty { return 0 }
    }
}

fn find_pos(arr: []i32, target: i32): OptionI32 {
    loop i, v in arr {
        if v == target {
            return .Some(i32(i))
        }
    }
    return .None
}

fn sum_two_targets(arr: []i32, a: i32, b: i32): OptionI32 {
    defer print("defer-opt")
    var idx_a = find_pos(arr, a)?
    var idx_b = find_pos(arr, b)?
    return .Some(idx_a + idx_b)
}

fn parse_positive(s: str): ParseRes {
    if len(s) == 0 {
        return .Err("empty input")
    }
    if s[0] == 45 {
        return .Err("negative number")
    }
    var acc: i32 = 0
    loop b in s {
        if b < 48 || b > 57 {
            return .Err("invalid digit")
        }
        acc = acc * 10 + i32(b - 48)
    }
    return .Ok(acc)
}

fn parse_point(sx: str, sy: str): PointRes {
    defer print("defer-parse-point")
    var x = parse_positive(sx)?
    var y = parse_positive(sy)?
    return .Ok(Point { x: x, y: y })
}

fn main() {
    // 1. Tagged union construction, inferred `.Variant`, methods, and destructuring match
    var s1: Shape = .Circle(7)
    var s2 = Shape.Rect(Point { x: 15, y: 27 })
    var s3: Shape = .Label("Antimony")
    var s4: Shape = .Empty
    print(s1.describe())
    print(s2.describe())
    print(s3.describe())
    print(s4.describe())

    // 2. Array of tagged unions & iteration
    var shapes[3]: Shape = [
        Shape.Circle(3),
        Shape.Rect(Point { x: 10, y: 20 }),
        Shape.Empty
    ]
    var total: i32 = 0
    loop sh in shapes {
        total += sh.describe()
    }
    print(total)

    // 3. Option `?` propagation (both Some and None paths + defer execution)
    var nums[4]: i32 = [10, 20, 30, 40]
    match sum_two_targets(nums, 20, 40) {
        .Some(v) { print(v) }
        .None { print(-1) }
    }
    match sum_two_targets(nums, 20, 99) {
        .Some(v) { print(v) }
        .None { print(-1) }
    }

    // 4. Result `?` propagation (Ok and Err paths with `str` payload + struct Ok payload + defer)
    match parse_point("12", "34") {
        .Ok(pt) { print(pt.x * 100 + pt.y) }
        .Err(msg) { print(msg) }
    }
    match parse_point("12", "-5") {
        .Ok(pt) { print(pt.x * 100 + pt.y) }
        .Err(msg) { print(msg) }
    }
    match parse_point("12x", "34") {
        .Ok(pt) { print(pt.x * 100 + pt.y) }
        .Err(msg) { print(msg) }
    }
}
"@
$phase12_expected = "49`n42`n8`n0`n39`ndefer-opt`n4`ndefer-opt`n-1`ndefer-parse-point`n1234`ndefer-parse-point`nnegative number`ndefer-parse-point`ninvalid digit"

Test-RunOk "phase12_tagged_unions_and_try" $phase12_code $phase12_expected
Test-RunLlvm "phase12_tagged_unions_and_try_llvm" $phase12_code $phase12_expected

# 21. Phase 13: Compile-Time Generics ([T]) & Standard Collections (Vec[T], HashMap[K, V])
Test-CompileError "generic_type_arity_mismatch" @"
struct Box[T] { val: T }
fn main() {
    var b: Box[i32, i64]
}
"@ "expects 1 type argument(s), got 2"

Test-CompileError "generic_fn_infer_fail" @"
fn id[T](x: i32): T {
    return 0
}
fn main() {
    var y = id(5)
}
"@ "cannot infer type parameter 'T' for call to 'id'"

Test-CompileError "generic_fn_arity_mismatch" @"
fn pair_sum[T](a: T, b: T): T {
    return a + b
}
fn main() {
    print(pair_sum[i32, i64](1, 2))
}
"@ "expects 1 type argument(s), got 2"

$phase13_code = @"
import "std/vec.sb"
import "std/map.sb"

struct Pair[A, B] {
    first: A
    second: B
}

fn (p: Pair[A, B]) swap(): Pair[B, A] {
    return Pair[B, A] { first: p.second, second: p.first }
}

enum Result[T, E] {
    Ok(T)
    Err(E)
}

fn max_val[T](a: T, b: T): T {
    if a > b {
        return a
    }
    return b
}

fn swap_val[T](a: *T, b: *T) {
    var tmp = *a
    *a = *b
    *b = tmp
}

fn checked_div(a: i64, b: i64): Result[i64, str] {
    if b == 0 {
        return .Err("div by zero")
    }
    return .Ok(a / b)
}

fn compute_ratio(x: i64, y: i64, z: i64): Result[Pair[i64, i64], str] {
    var q1 = checked_div(x, y)?
    var q2 = checked_div(q1, z)?
    return .Ok(Pair[i64, i64] { first: q1, second: q2 })
}

struct Point {
    x: i32
    y: i32
}

fn main() {
    // 1. Generic struct, generic method, and nested generic struct
    var p = Pair[i32, str] { first: 42, second: "hello" }
    print(p.first)
    print(p.second)
    var sw = p.swap()
    print(sw.first)
    print(sw.second)

    // 2. Generic functions (both explicit [T] and type-inferred calls)
    print(max_val[i64](100, 250))
    print(max_val(99, 12))
    var x: i32 = 10
    var y: i32 = 90
    swap_val(&x, &y)
    print(x)
    print(y)

    var s1 = "alpha"
    var s2 = "beta"
    swap_val(&s1, &s2)
    print(s1)
    print(s2)

    // 3. Generic Result[T, E] with `?` operator propagation
    match compute_ratio(100, 5, 4) {
        .Ok(res) {
            print(res.first)
            print(res.second)
        }
        .Err(msg) { print(msg) }
    }
    match compute_ratio(100, 0, 4) {
        .Ok(res) { print(res.first) }
        .Err(msg) { print(msg) }
    }

    // 4. Standard generic dynamic array Vec[T] (Vec[i64], Vec[str], Vec[Point])
    var nums: Vec[i64]
    nums.init(2)
    defer nums.free()
    loop i in 1..7 {
        nums.push(i64(i * 10))
    }
    print(nums.len)
    print(nums.pop())
    nums.set(0, 99)
    var sum: i64 = 0
    loop v in nums.as_slice() {
        sum += v
    }
    print(sum)

    var words: Vec[str]
    words.init(0)
    defer words.free()
    words.push("Antimony")
    words.push("Generics")
    words.push("Fast")
    print(words.len)
    print(words.get(0))
    print(words.get(1))
    print(words.pop())

    var pts: Vec[Point]
    pts.init(2)
    defer pts.free()
    pts.push(Point { x: 3, y: 4 })
    pts.push(Point { x: 10, y: 20 })
    var pt_sum: i32 = 0
    loop pt in pts.as_slice() {
        pt_sum += pt.x + pt.y
    }
    print(pt_sum)

    // 5. Standard generic hash table HashMap[K, V] (str keys and integer keys)
    var scores: HashMap[str, i64]
    scores.init(4)
    defer scores.free()
    scores.put("alice", 100)
    scores.put("bob", 200)
    scores.put("charlie", 300)
    scores.put("alice", 150)
    print(scores.len)
    print(scores.contains("bob"))
    print(scores.contains("dave"))
    // Lookup using a sliced string (different pointer, same content)
    var full = "prefix:alice:suffix"
    var sliced_key = full[7..12]
    match scores.get(sliced_key) {
        .Some(v) { print(v) }
        .None { print(-1) }
    }
    print(scores.get_or("dave", -99))
    print(scores.remove("bob"))
    print(scores.contains("bob"))
    print(scores.len)

    var id_map: HashMap[i32, str]
    id_map.init(4)
    defer id_map.free()
    loop k in 1..21 {
        if k % 2 == 0 {
            id_map.put(k, "even")
        } else {
            id_map.put(k, "odd")
        }
    }
    print(id_map.len)
    print(id_map.get_or(7, "none"))
    print(id_map.get_or(18, "none"))
    print(id_map.get_or(99, "none"))
}
"@
$phase13_expected = "42`nhello`nhello`n42`n250`n99`n90`n10`nbeta`nalpha`n20`n5`ndiv by zero`n6`n60`n239`n3`nAntimony`nGenerics`nFast`n37`n3`ntrue`nfalse`n150`n-99`ntrue`nfalse`n2`n20`nodd`neven`nnone"

Test-RunOk "phase13_generics_and_collections" $phase13_code $phase13_expected
Test-RunLlvm "phase13_generics_and_collections_llvm" $phase13_code $phase13_expected

# 22. Phase 14: First-Class Function Pointers, Anonymous Functions & std/sort.sb
Test-CompileError "fnptr_call_non_fn" @"
fn main() {
    var x: i32 = 42
    x(10)
}
"@ "'x' is not a function"

Test-CompileError "fnptr_wrong_arg_count" @"
fn add(a: i32, b: i32): i32 { return a + b }
fn main() {
    var f: fn(i32, i32): i32 = add
    print(f(1))
}
"@ "expects 2 argument(s), got 1"

Test-CompileError "fnptr_type_mismatch" @"
fn add(a: i32, b: i32): i32 { return a + b }
fn main() {
    var f: fn(i64): i64 = add
}
"@ "type mismatch: expected 'fn(i64):i64', got 'fn(i32,i32):i32'"

Test-CompileError "anon_fn_no_capture" @"
fn main() {
    var outer: i32 = 10
    var f = fn(x: i32): i32 { return x + outer }
    print(f(5))
}
"@ "undeclared identifier 'outer'"

Test-RunTrap "fnptr_null_call_trap" @"
fn main() {
    var f: fn(i32): i32 = null
    print(f(42))
}
"@ "null function pointer call"

$phase14_code = @"
import "std/sort.sb"

fn add(a: i64, b: i64): i64 { return a + b }
fn mul(a: i64, b: i64): i64 { return a * b }

struct Handler {
    name: str
    op: fn(i64, i64): i64
}

fn choose_op(is_mul: bool): fn(i64, i64): i64 {
    if is_mul {
        return mul
    }
    return add
}

fn fold[T](s: []T, init: T, combine: fn(T, T): T): T {
    var acc = init
    loop v in s {
        acc = combine(acc, v)
    }
    return acc
}

struct Player {
    name: str
    score: i32
}

fn main() {
    // 1. Function pointer variables, equality with null, and returning function pointers
    var fp: fn(i64, i64): i64 = null
    print(fp == null)
    fp = choose_op(false)
    print(fp != null)
    print(fp == add)
    print(fp(15, 27))
    print(choose_op(true)(6, 7))

    // 2. Function pointers inside structs and fixed arrays
    var h = Handler { name: "adder", op: add }
    print(h.name)
    print(h.op(100, 23))

    var ops: [2]fn(i64, i64): i64 = [add, mul]
    print(ops[0](10, 5))
    print(ops[1](10, 5))

    // 3. Stateless anonymous functions (`fn(...) { ... }`) & generic higher-order functions
    var vals: [5]i64 = [1, 2, 3, 4, 5]
    var sum = fold(vals, 0, fn(acc: i64, x: i64): i64 { return acc + x })
    var prod = fold(vals, 1, fn(acc: i64, x: i64): i64 { return acc * x })
    print(sum)
    print(prod)

    // 4. Standard generic sorting & binary search (`std/sort.sb`)
    var nums: [10]i32 = [42, 7, 19, -5, 100, 3, 42, 0, 88, 12]
    print(is_sorted(nums))
    sort(nums)
    print(is_sorted(nums))
    print(nums[0])
    print(nums[4])
    print(nums[9])

    print(binary_search(nums, 19))
    print(binary_search(nums, 999))

    // Custom comparator sort (descending order) using anonymous function
    sort_by(nums, fn(a: i32, b: i32): bool { return a > b })
    print(is_sorted_by(nums, fn(a: i32, b: i32): bool { return a > b }))
    print(nums[0])
    print(nums[9])

    reverse(nums)
    print(is_sorted(nums))

    // Sorting structs by field using `sort_by` + anonymous function
    var players: [4]Player = [
        Player { name: "Bob", score: 120 },
        Player { name: "Alice", score: 350 },
        Player { name: "Dave", score: 90 },
        Player { name: "Carol", score: 240 }
    ]
    sort_by(players, fn(a: Player, b: Player): bool { return a.score > b.score })
    print(players[0].name)
    print(players[1].name)
    print(players[2].name)
    print(players[3].name)
}
"@
$phase14_expected = "true`ntrue`ntrue`n42`n42`nadder`n123`n15`n50`n15`n120`nfalse`ntrue`n-5`n12`n100`n5`n-1`ntrue`n100`n-5`ntrue`nAlice`nCarol`nBob`nDave"

Test-RunOk "phase14_fnptr_and_sort" $phase14_code $phase14_expected
Test-RunLlvm "phase14_fnptr_and_sort_llvm" $phase14_code $phase14_expected

# 23. Phase 15: OS Threads, Mutex/RwLock, and Hardware Atomics (std/thread.sb)
Test-CompileError "atomic_bad_ptr_type" @"
fn main() {
    var x: i32 = 10
    print(atomic_add(&x, 1))
}
"@ "'atomic_add' requires a '*i64' pointer first argument"

Test-RunTrap "atomic_null_ptr_trap" @"
fn main() {
    var p: *i64 = null
    print(atomic_add(p, 1))
}
"@ "null pointer in atomic_add"

$phase15_code = @"
import "std/thread.sb"

struct SharedCtx {
    mtx: Mutex
    rw: RwLock
    atomic_sum: AtomicI64
    mutex_sum: i64
    iters: i64
}

fn worker_fn(raw: *u8): u32 {
    var ctx = ptr_cast(*SharedCtx, raw)
    loop i in 0..ctx.iters {
        ctx.atomic_sum.fetch_add(1)
        ctx.mtx.lock()
        ctx.mutex_sum += 1
        ctx.mtx.unlock()
    }
    return 7
}

fn main() {
    // 1. Hardware atomic intrinsics & AtomicI64 methods
    var a: AtomicI64
    a.init(100)
    print(a.load())
    print(a.fetch_add(25))
    print(a.load())
    print(a.fetch_sub(5))
    print(a.load())
    print(a.cas(120, 500))
    print(a.cas(120, 999))
    print(a.load())

    // 2. Multi-threaded OS execution with 4 threads, Mutex, RwLock, and AtomicI64
    var ctx = SharedCtx { iters: 10000 }
    ctx.mtx.init()
    ctx.rw.init()
    ctx.atomic_sum.init(0)
    ctx.mutex_sum = 0

    ctx.rw.write_lock()
    ctx.rw.write_unlock()
    ctx.rw.read_lock()
    ctx.rw.read_unlock()

    var raw_ctx = ptr_cast(*u8, &ctx)
    var t0 = spawn(worker_fn, raw_ctx)
    var t1 = spawn(worker_fn, raw_ctx)
    var t2 = spawn(worker_fn, raw_ctx)
    var t3 = spawn(worker_fn, raw_ctx)

    var c0 = t0.join()
    var c1 = t1.join()
    var c2 = t2.join()
    var c3 = t3.join()

    print(c0 + c1 + c2 + c3)
    print(ctx.atomic_sum.load())
    print(ctx.mutex_sum)
    print(current_thread_id() > u32(0))
}
"@
$phase15_expected = "100`n100`n125`n125`n120`ntrue`nfalse`n500`n28`n40000`n40000`ntrue"

Test-RunOk "phase15_threads_and_atomics" $phase15_code $phase15_expected
Test-RunLlvm "phase15_threads_and_atomics_llvm" $phase15_code $phase15_expected

# 24. Phase 16: Native Function Inlining, Parameter Aliasing & Strength Reduction
$phase16_code = @"
import "std/vec.sb"

fn sq(x: i64): i64 {
    return x * x
}

fn sum_sq(a: i64, b: i64): i64 {
    return sq(a) + sq(b)
}

fn clamp_val(v: i64, lo: i64, hi: i64): i64 {
    if v < lo {
        return lo
    }
    if v > hi {
        return hi
    }
    return v
}

fn max2(a: i64, b: i64): i64 {
    if a > b {
        return a
    }
    return b
}

fn main() {
    // 1. Multi-level and nested same-callee inlining (`max2(max2(a, b), max2(c, d))`)
    print(sum_sq(3, 4))
    print(max2(max2(10, 50), max2(99, 25)))

    var acc: i64 = 0
    loop i in 0..100 {
        acc += clamp_val(i64(i), 20, 80)
    }
    print(acc)

    // 2. Signed & unsigned power-of-two and constant division/modulo strength reduction
    var n1: i64 = -15
    var n2: i64 = -16
    var n3: i64 = -17
    print(n1 / 4)
    print(n1 % 4)
    print(n2 / 4)
    print(n2 % 4)
    print(n3 / 4)
    print(n3 % 4)
    print(n1 / 2)
    print(n1 % 2)
    print(n1 / 1)
    print(n1 % 1)
    print(n1 / 7)
    print(n1 % 7)

    var u: u64 = 135
    print(u / 8)
    print(u % 8)
    print(u / 10)
    print(u % 10)

    // 3. Inlined Vec[T] methods inside a loop
    var v: Vec[i64]
    v.init(8)
    defer v.free()
    loop i in 0..8 {
        v.push(i64(i * 3))
    }
    var total: i64 = 0
    loop i in 0..8 {
        v.set(i64(i), v.get(i64(i)) + 1)
        total += v.get(i64(i))
    }
    print(total)
}
"@
$phase16_expected = "25`n99`n4970`n-3`n-3`n-4`n0`n-4`n-1`n-7`n-1`n-15`n0`n-2`n-1`n16`n7`n13`n5`n92"

Test-RunOk "phase16_inlining_and_strength_reduction" $phase16_code $phase16_expected
Test-RunLlvm "phase16_inlining_and_strength_reduction_llvm" $phase16_code $phase16_expected

# 25. Phase 17: XMM Expression-Tree Evaluation & Range-Loop Bounds-Check Elimination
$phase17_code = @"
fn mandelbrot_point(cr: f64, ci: f64, max_iter: i32): i32 {
    var zr: f64 = 0.0
    var zi: f64 = 0.0
    loop iter in 0..max_iter {
        if zr * zr + zi * zi > 4.0 {
            return iter
        }
        var next_zr = zr * zr - zi * zi + cr
        zi = 2.0 * zr * zi + ci
        zr = next_zr
    }
    return max_iter
}

fn sum_slice(s: []i64): i64 {
    var acc: i64 = 0
    loop i in 0..len(s) {
        acc += s[i]
    }
    return acc
}

fn main() {
    // 1. Multi-register XMM expression trees (Mandelbrot kernel + compound float assignments)
    print(mandelbrot_point(0.0, 0.0, 100))
    print(mandelbrot_point(1.0, 1.0, 100))
    print(mandelbrot_point(-0.5, 0.0, 100))

    var f_acc: f64 = 1.5
    loop i in 1..6 {
        f_acc += f64(i) * 0.25 - (-0.5)
    }
    print(f_acc)

    // 2. Range-loop bounds-check elimination on fixed-size arrays and slices
    var arr: [16]i64 = []
    loop i in 0..16 {
        arr[i] = i64(i * 10)
    }
    print(arr[0])
    print(arr[15])
    print(sum_slice(arr))
}
"@
$phase17_expected = "100`n2`n100`n7.75`n0`n150`n1200"

Test-RunOk "phase17_xmm_and_loop_bce" $phase17_code $phase17_expected
Test-RunLlvm "phase17_xmm_and_loop_bce_llvm" $phase17_code $phase17_expected

# 26. Phase 18: SIB indexed loads, register compound ops, fused XMM branches, inline reg/const propagation
$phase18_code = @"
fn sum_i32(s: []i32): i64 {
    var t: i64 = 0
    var i: i64 = 0
    loop i < len(s) {
        t += i64(s[i])
        i += 1
    }
    return t
}

fn sum_u8(s: []u8): i64 {
    var t: i64 = 0
    var i: i64 = 0
    loop i < len(s) {
        t += i64(s[i])
        i += 1
    }
    return t
}

fn sum_ptr(p: *i32, n: i64): i64 {
    var t: i64 = 0
    var i: i64 = 0
    loop i < n {
        t += i64(p[i])
        i += 1
    }
    return t
}

fn mix(n: i64): i64 {
    var acc: i64 = 1
    var k: i64 = 3
    loop i in 0..n {
        acc *= k
        acc ^= i
        acc -= i
        acc &= 0xFFFFFF
        acc |= k
    }
    return acc
}

fn cmp_code(a: f64, b: f64): i32 {
    var code = 0
    if a < b { code += 1 }
    if a <= b { code += 2 }
    if a > b { code += 4 }
    if a >= b { code += 8 }
    return code
}

fn scale_add(x: i64, m: i64, b: i64): i64 {
    var t = x * m
    return t + b
}

fn div_mix(a: i64, b: i64): i64 {
    return (a / 4) + (b % 7) * (a / 3) - (b / 5)
}

fn main() {
    // 1. SIB loads: sign-extended i32, zero-extended u8, raw pointer
    var data: [8]i32 = [5, -3, 7, 100, -50, 2, 9, 1]
    var bytes: [4]u8 = [200, 10, 255, 1]
    print(sum_i32(data))
    print(sum_u8(bytes))
    print(sum_ptr(&data[0], 8))

    // 2. In-register compound ops with non-constant right-hand sides
    print(mix(5))

    // 3. Fused float branches, including unordered (NaN) comparisons
    var zero: f64 = 0.0
    var nan = zero / zero
    print(cmp_code(1.0, 2.0))
    print(cmp_code(2.0, 1.0))
    print(cmp_code(1.5, 1.5))
    print(cmp_code(nan, 1.0))
    var x: f64 = 0.0
    var steps = 0
    loop x < 10.0 {
        x += 1.5
        steps += 1
    }
    print(steps)

    // 4. Inlining with constant and variable arguments; callee locals in registers
    var v: i64 = 9
    print(scale_add(7, 6, -2))
    print(scale_add(v, 3, 1))
    print(bump_via_ptr(10))

    // 5. Constant-divisor division inside scratch-register expressions
    var a: i64 = 100
    var b: i64 = 23
    print(div_mix(a, b))
    print(div_mix(-a, -b))
}

// Defined after main on purpose: its '&local' must be seen before main inlines it.
fn bump_via_ptr(x: i64): i64 {
    var local: i64 = x
    var p = &local
    *p = *p + 5
    return local
}
"@
$phase18_expected = "71`n466`n71`n203`n3`n12`n10`n0`n7`n40`n28`n15`n87`n45"

Test-RunOk "phase18_sib_regops_xmm_branches" $phase18_code $phase18_expected
Test-RunOk "phase18_sib_regops_xmm_branches_release" $phase18_code $phase18_expected -Release
Test-RunLlvm "phase18_sib_regops_xmm_branches_llvm" $phase18_code $phase18_expected

# Release mode: register compound ops must wrap and re-normalize sub-64-bit types.
$phase18_wrap_code = @"
fn main() {
    var w: i32 = 2147483647
    var one: i32 = 1
    w += one
    print(w)
    var b: u8 = 250
    var six: u8 = 6
    b += six
    print(b)
    var m: i32 = 65536
    var m2: i32 = 65536
    m *= m2
    print(m)
}
"@
Test-RunOk "phase18_reg_compound_wrap_release" $phase18_wrap_code "-2147483648`n0`n0" -Release

# Debug mode: SIB fast path must keep the bounds check when the index is not range-proven.
$phase18_oob_code = @"
fn probe(s: []i64, n: i64): i64 {
    var t: i64 = 0
    var i: i64 = 0
    loop i <= n {
        t += s[i]
        i += 1
    }
    return t
}

fn main() {
    var a: [4]i64 = [1, 2, 3, 4]
    print(probe(a, 4))
}
"@
Test-RunTrap "phase18_sib_oob_trap" $phase18_oob_code "index out of bounds"

# Regression: a callee compiled AFTER its caller that takes '&local' must not have that local
# placed in a spare register when inlined (previously printed 10 instead of 15).
$phase18_addr_code = @"
fn main() {
    print(bump_via_ptr(10))
}

fn bump_via_ptr(x: i64): i64 {
    var local: i64 = x
    var p = &local
    *p = *p + 5
    return local
}
"@
Test-RunOk "phase18_inline_addr_taken_local" $phase18_addr_code "15"
Test-RunOk "phase18_inline_addr_taken_local_release" $phase18_addr_code "15" -Release

# Verify --emit-llvm directly emits genuine LLVM IR instructions for GEP, atomics, defer, generics, fnptrs, slices, tagged unions.
$phase19_ir_code = @"
enum Outcome {
    Ok(i64)
    Err(i32)
}

struct Boxed[T] {
    val: T
    tag: i64
}

fn make_box[T](v: T, t: i64): Boxed[T] {
    return Boxed[T] { val: v, tag: t }
}

fn step(n: i64): i64 {
    return n * 2
}

fn run_step(cb: fn(i64): i64, x: i64): i64 {
    return cb(x)
}

fn checked_inc(x: i64): Outcome {
    if x < 0 {
        return Outcome.Err(1)
    }
    return Outcome.Ok(x + 1)
}

fn try_wrapper(s: []i64, p: *i64): Outcome {
    var acc: i64 = 0
    defer {
        atomic_add(p, acc)
    }
    loop v in s {
        acc += checked_inc(v)?
    }
    var b = make_box(acc, 3)
    return Outcome.Ok(run_step(step, b.val + b.tag))
}

fn main() {
    var arr: [3]i64 = [1, 2, 3]
    var counter: i64 = 10
    match try_wrapper(arr, &counter) {
        Outcome.Ok(r) {
            print(r)
        }
        Outcome.Err(e) {
            print(e)
        }
    }
    print(atomic_load(&counter))
}
"@
Test-RunLlvm "phase19_direct_llvm_ir_features" $phase19_ir_code "24`n19"
if (Should-RunTest "phase19_direct_llvm_ir_syntax" $true) {
    $phase19_ll = Get-Content -Path (Join-Path $tmp "phase19_direct_llvm_ir_features.ll") -Raw
    if ($phase19_ll -notmatch 'getelementptr ' -or $phase19_ll -notmatch 'target datalayout' -or $phase19_ll -notmatch 'atomicrmw add') {
        throw "FAIL [phase19_direct_llvm_ir_features]: missing expected direct LLVM IR ops (getelementptr/target datalayout/atomicrmw)"
    }
    $script:PassedCount++
    Write-Host "PASS [llvm-IR-check] phase19_direct_llvm_ir_syntax"
}

# 28. End-to-end test for examples/sbwc.sb (native x64 and --llvm)
$sbwcSrc = Join-Path $root "examples\sbwc.sb"
$sbwcNative = Join-Path $tmp "sbwc_native.exe"
$sbwcLlvm   = Join-Path $tmp "sbwc_llvm.exe"
$sbwcF1     = Join-Path $tmp "sbwc_sample1.txt"
$sbwcF2     = Join-Path $tmp "sbwc_sample2.txt"
$runSbwcNative = Should-RunTest "sbwc_native"
$runSbwcLlvm   = Should-RunTest "sbwc_llvm" $true
if ($runSbwcNative -or $runSbwcLlvm) {
    [System.IO.File]::WriteAllBytes($sbwcF1, [System.Text.Encoding]::ASCII.GetBytes("alpha beta foo`ngamma foo`n"))
    [System.IO.File]::WriteAllBytes($sbwcF2, [System.Text.Encoding]::ASCII.GetBytes("one two`nfoo bar foo foo`n"))
}

$sbwcPairs = @()
if ($runSbwcNative) {
    $null = & $sbc $sbwcSrc -o $sbwcNative 2>&1
    if ($LASTEXITCODE -ne 0) { throw "FAIL [sbwc_native]: compile failed" }
    $sbwcPairs += ,@("sbwc_native", $sbwcNative)
}
if ($runSbwcLlvm) {
    $null = & $sbc $sbwcSrc --llvm -o $sbwcLlvm 2>&1
    if ($LASTEXITCODE -ne 0) { throw "FAIL [sbwc_llvm]: compile failed" }
    $sbwcPairs += ,@("sbwc_llvm", $sbwcLlvm)
}

foreach ($pair in $sbwcPairs) {
    $tname = $pair[0]
    $texe  = $pair[1]
    $lines = @(& $texe -p foo $sbwcF1 $sbwcF2)
    if ($LASTEXITCODE -ne 0) { throw "FAIL [$tname]: exited with code $LASTEXITCODE" }
    if ($lines.Count -ne 4) { throw "FAIL [$tname]: expected 4 lines, got $($lines.Count): $($lines -join ' | ')" }
    if ($lines[0].Trim() -ne "lines=2 words=5 bytes=25 matches=2 $sbwcF1") { throw "FAIL [$tname]: row 0 mismatch: $($lines[0])" }
    if ($lines[1].Trim() -ne "lines=2 words=6 bytes=24 matches=3 $sbwcF2") { throw "FAIL [$tname]: row 1 mismatch: $($lines[1])" }
    if ($lines[2].Trim() -ne "lines=4 words=11 bytes=49 matches=5 TOTAL")  { throw "FAIL [$tname]: total mismatch: $($lines[2])" }
    if ($lines[3].Trim() -notmatch '^elapsed_us=\d+$') { throw "FAIL [$tname]: missing elapsed_us: $($lines[3])" }
    # Single-file run without -p omits matches= and TOTAL
    $single = @(& $texe $sbwcF1)
    if ($LASTEXITCODE -ne 0) { throw "FAIL [$tname-single]: exited with code $LASTEXITCODE" }
    if ($single.Count -ne 2 -or $single[0].Trim() -ne "lines=2 words=5 bytes=25 $sbwcF1" -or $single[1].Trim() -notmatch '^elapsed_us=\d+$') {
        throw "FAIL [$tname-single]: unexpected output: $($single -join ' | ')"
    }
    # Missing file returns non-zero
    $null = & $texe (Join-Path $tmp "does_not_exist_999.txt") 2>&1
    if ($LASTEXITCODE -eq 0) { throw "FAIL [$tname-missing]: expected non-zero exit code for missing file" }
    $script:PassedCount++
    Write-Host "PASS [e2e]           $tname"
}

# 29. Phase 20: Remaining Language Design Features
#     (formatted print, char literals, raw strings, type aliases, *const/[]const, pub/priv)

# 29a. Formatted print("...", args...)
$fmt_print_code = @'
fn main() {
    var age: i32 = 25
    print("my age is {} years old", age)
    var b: bool = true
    var pi: f64 = 2.5
    var u: u64 = 99
    var ch: u8 = 'A'
    print("mix: {} {} {} {} {} {}", -7, b, false, pi, u, ch)
    print("escaped {{braces}} and value={{x={}}}", 42)
    print("first={} second={}", "hi", "bye")
    print("{}-{}", 10, 20)
    print("single {} arg literal stays literal")
}
'@
$fmt_print_expected = @(
    "my age is 25 years old"
    "mix: -7 true false 2.5 99 65"
    "escaped {braces} and value={x=42}"
    "first=hi second=bye"
    "10-20"
    "single {} arg literal stays literal"
) -join "`n"
Test-RunOk   "phase20_fmt_print"      $fmt_print_code $fmt_print_expected
Test-RunLlvm "phase20_fmt_print_llvm" $fmt_print_code $fmt_print_expected

Test-CompileError "fmt_print_unmatched_open"  'fn main() { print("bad {", 1) }'      "invalid '{'"
Test-CompileError "fmt_print_unmatched_close" 'fn main() { print("bad }", 1) }'      "unmatched '}'"
Test-CompileError "fmt_print_named_spec"      'fn main() { print("bad {x}", 1) }'    "invalid '{'"
Test-CompileError "fmt_print_too_few_args"    'fn main() { print("{} {}", 1) }'      "too many '{}' placeholders"
Test-CompileError "fmt_print_too_many_args"   'fn main() { print("{}", 1, 2) }'      "too many arguments for 'print'"
Test-CompileError "fmt_print_nonlit"          "fn main() {`n var s = `"{}`"`n print(s, 1)`n}" "must be a string literal"

# 29b. Character literals and raw string literals
$char_raw_code = @'
fn is_upper(c: u8): bool {
    return c >= 'A' && c <= 'Z'
}

fn main() {
    var a: u8 = 'A'
    var z: u8 = 'z'
    var d = 'z' - 'a'
    var nl = '\n'
    var tab = '\t'
    var sq = '\''
    var hex: u8 = '\x41'
    print("ch={} {} {} {} {} {} {} {}", a == hex && a == '\x41', is_upper(a), is_upper(z), d, nl, tab, sq, '\0')

    var raw1 = `C:\Users\demo\n\t\"`
    print(raw1)
    print(len(raw1))
    var raw2 = `say "hi" & 'bye'`
    print(raw2)
}
'@
$char_raw_expected = @(
    "ch=true true false 25 10 9 39 0"
    'C:\Users\demo\n\t\"'
    "19"
    "say `"hi`" & 'bye'"
) -join "`n"
Test-RunOk   "phase20_char_and_raw_str"      $char_raw_code $char_raw_expected
Test-RunLlvm "phase20_char_and_raw_str_llvm" $char_raw_code $char_raw_expected

Test-CompileError "char_empty"        "fn main() { var c = '' }"         "empty character literal"
Test-CompileError "char_multi"        "fn main() { var c = 'ab' }"       "multi-character literal"
Test-CompileError "char_unterminated" "fn main() {`n var c = 'a`n}" "unterminated character literal"
Test-CompileError "raw_str_unterm"    'fn main() { var s = `abc }'      "unterminated raw string literal"

# 29c. Type aliases (top-level, forward, generic, method-on-alias, local)
$type_alias_code = @'
type PairAlias = Pair

struct Pair {
    x: i32
    y: i32
}

struct Wrap[T] {
    item: T
}

type Byte = u8
type ReadBytes = []const Byte
type ConstI32Ptr = *const i32
type WrapAlias[T] = Wrap[T]

fn (p: *PairAlias) sum(): i32 {
    return p.x + p.y
}

fn sum_bytes(b: ReadBytes): i32 {
    var acc: i32 = 0
    loop v in b {
        acc += i32(v)
    }
    return acc
}

fn read_ptr(p: ConstI32Ptr): i32 {
    return *p
}

fn main() {
    type LocalI64 = i64
    var p = PairAlias { x: 11, y: 31 }
    print("sum={} size={}", p.sum(), sizeof(PairAlias))

    var w = WrapAlias[LocalI64] { item: 777 }
    print("wrap={}", w.item)

    var arr[3]: Byte = ['A', 'B', 1]
    var v: i32 = 123
    var cp = ptr_cast(ConstI32Ptr, &v)
    print("bytes={} cp={}", sum_bytes(arr), read_ptr(cp))
}
'@
$type_alias_expected = @(
    "sum=42 size=8"
    "wrap=777"
    "bytes=132 cp=123"
) -join "`n"
Test-RunOk   "phase20_type_aliases"      $type_alias_code $type_alias_expected
Test-RunLlvm "phase20_type_aliases_llvm" $type_alias_code $type_alias_expected

Test-CompileError "type_alias_cycle"         "type A = B`ntype B = A`nfn main() { var x: A = 1 }" "cyclic type alias"
Test-CompileError "type_alias_local_generic" "fn main() { type L[T] = T }"                       "only allowed at top level"

# 29d. Read-only pointers (*const T) and read-only slices ([]const T)
$const_ptr_code = @'
struct Counter {
    val: i32
}

fn (c: *const Counter) get(): i32 {
    return c.val
}

fn (c: *Counter) bump() {
    c.val += 1
}

fn sum_ro(s[]: const i32, p: *const i32): i32 {
    var total = *p
    loop x in s {
        total += x
    }
    return total
}

fn main() {
    var ctr = Counter { val: 10 }
    ctr.bump()
    var cp: *const Counter = &ctr
    print("ctr={} cp={}", ctr.get(), cp.get())

    var arr[4]: i32 = [1, 2, 3, 4]
    var mp: *i32 = &arr[0]
    var rop: *const i32 = mp
    var ros = rop[1..4]
    var rp2: *const i32 = &*rop
    var rp3: *const i32 = &ros[1]
    print("ro={} diff={} eq={} deref={} elem={}", sum_ro(arr, rop), (rop + 2) - mp, mp == rop, *rp2, *rp3)

    var mut_sl[]: i32 = arr[0..2]
    var ro_sl: []const i32 = mut_sl
    print("ro_sl={} len={}", ro_sl[1], len(ro_sl))
}
'@
$const_ptr_expected = @(
    "ctr=11 cp=11"
    "ro=11 diff=2 eq=true deref=1 elem=3"
    "ro_sl=2 len=2"
) -join "`n"
Test-RunOk   "phase20_const_ptr_slice"      $const_ptr_code $const_ptr_expected
Test-RunLlvm "phase20_const_ptr_slice_llvm" $const_ptr_code $const_ptr_expected

Test-CompileError "const_ptr_write"       "fn f(p: *const i32) { *p = 5 }`nfn main() {}"                  "cannot mutate or take mutable address"
Test-CompileError "const_ptr_index_write" "fn f(p: *const i32) { p[0] = 5 }`nfn main() {}"                "cannot mutate or take mutable address"
Test-CompileError "const_ptr_field_write" "struct S { x: i32 }`nfn f(p: *const S) { p.x = 5 }`nfn main() {}" "cannot mutate or take mutable address"
Test-CompileError "const_slice_write"     "fn f(s[]: const i32) { s[0] = 5 }`nfn main() {}"              "cannot mutate or take mutable address"
Test-CompileError "const_ptr_addr_deref"  "fn f(cp: *const i32) { var mp: *i32 = &*cp }`nfn main() {}"   "type mismatch"
Test-CompileError "const_slice_addr_elem" "fn f(cs[]: const i32) { var mp: *i32 = &cs[0] }`nfn main() {}" "type mismatch"
Test-CompileError "const_ptr_addr_write"  "fn f(cp: *const i32) { *(&*cp) = 5 }`nfn main() {}"            "cannot mutate or take mutable address"
Test-CompileError "const_ptr_to_mut"      "fn f(cp: *const i32) { var mp: *i32 = cp }`nfn main() {}"     "type mismatch"
Test-CompileError "const_slice_to_mut"    "fn f(cs[]: const i32) { var ms[]: i32 = cs }`nfn main() {}"  "type mismatch"
Test-CompileError "const_ptr_mut_method"  "struct C { x: i32 }`nfn (c: *C) m() { c.x += 1 }`nfn f(cp: *const C) { cp.m() }`nfn main() {}" "cannot call mutable pointer-receiver method"
Test-CompileError "const_ptr_atomic"      "fn f(cp: *const i64) { atomic_store(cp, 1) }`nfn main() {}"   "cannot mutate read-only pointer"

# 29e. Module visibility (pub and priv)
Set-Content -Path (Join-Path $tmp "vis_pub_mod.sb") -Value @'
priv const SECRET_PAD = 7
pub const VIS_BASE = 100

priv struct HiddenBox {
    v: i32
}

priv type HiddenAlias = i32

pub struct PubPt {
    x: i32
    y: i32
}

pub type PtAlias = PubPt

fn internal_mul(a: i32, b: i32): i32 {
    return a * b + SECRET_PAD
}

priv fn explicit_priv(a: i32): i32 {
    return a + 1
}

priv fn (p: *PubPt) secret_scale(): i32 {
    return p.x + p.y
}

pub fn (p: *const PubPt) read_total(): i32 {
    return p.x * 10 + p.y
}

pub fn compute_pub(a: i32, b: i32): i32 {
    var h = HiddenBox { v: explicit_priv(internal_mul(a, b)) }
    var d: HiddenAlias = h.v
    return d
}
'@ -Encoding UTF8

Set-Content -Path (Join-Path $tmp "vis_legacy_mod.sb") -Value @'
const LEGACY_BIAS = 5
fn legacy_add(a: i32, b: i32): i32 {
    return a + b + LEGACY_BIAS
}
priv fn legacy_secret(): i32 {
    return 99
}
'@ -Encoding UTF8

$vis_ok_code = @'
import "vis_pub_mod.sb"
import "vis_legacy_mod.sb"

fn main() {
    var p = PtAlias { x: 2, y: 3 }
    print("{} {} {} {}", VIS_BASE, compute_pub(3, 4), p.read_total(), legacy_add(10, 20))
}
'@
Test-RunOk   "phase20_visibility"      $vis_ok_code "100 20 23 35"
Test-RunLlvm "phase20_visibility_llvm" $vis_ok_code "100 20 23 35"

Test-CompileError "vis_implicit_priv_fn" "import `"vis_pub_mod.sb`"`nfn main() { print(internal_mul(2, 3)) }" "cannot access private"
Test-CompileError "vis_explicit_priv_fn" "import `"vis_pub_mod.sb`"`nfn main() { print(explicit_priv(2)) }"    "cannot access private"
Test-CompileError "vis_priv_const"       "import `"vis_pub_mod.sb`"`nfn main() { print(SECRET_PAD) }"          "cannot access private"
Test-CompileError "vis_priv_struct"      "import `"vis_pub_mod.sb`"`nfn main() { var h = HiddenBox { v: 1 } }" "cannot access private"
Test-CompileError "vis_priv_alias"       "import `"vis_pub_mod.sb`"`nfn main() { var x: HiddenAlias = 1 }"   "cannot access private"
Test-CompileError "vis_priv_method"      "import `"vis_pub_mod.sb`"`nfn main() { var p = PubPt { x: 1, y: 2 }`n print(p.secret_scale()) }" "cannot access private"
Test-CompileError "vis_legacy_priv_fn"   "import `"vis_legacy_mod.sb`"`nfn main() { print(legacy_secret()) }" "cannot access private"

# 30. Phase 21: std/math.sb Standard Math Library
$math_test_code = @'
import "std/math.sb"

fn main() {
    // Constants in both f64 and f32 contexts + IEEE-754 predicates
    var pi32: f32 = PI
    print("pi32={} nan={} inf={} neg_inf={} fin={}",
          approx_eq_f32(pi32, 3.1415927, 1.0e-5),
          is_nan(NAN), is_inf(INF), is_inf(NEG_INF), is_finite(PI))

    // CRT f64 trig, exp/log, pow, modf/frexp, rounding
    var ipart: f64 = 0.0
    var fpart = modf(3.75, &ipart)
    var fexp: i32 = 0
    var mant = frexp(12.0, &fexp)
    print("sqrt={} pow={} sin2+cos2={} hypot={} cbrt={} exp2={} log2={} fmod={}",
          approx_eq(sqrt(144.0), 12.0, 1.0e-12),
          approx_eq(pow(2.0 + 1.0, 3.0 + 1.0), 81.0, 1.0e-12),
          approx_eq(sin(0.7) * sin(0.7) + cos(0.7) * cos(0.7), 1.0, 1.0e-12),
          approx_eq(hypot(3.0, 4.0), 5.0, 1.0e-12),
          approx_eq(cbrt(-27.0), -3.0, 1.0e-12),
          approx_eq(exp2(10.0), 1024.0, 1.0e-9),
          approx_eq(log2(256.0), 8.0, 1.0e-12),
          approx_eq(fmod(7.5, 2.0), 1.5, 1.0e-12))

    print("modf={} {} frexp={} {} ldexp={}",
          ipart, fpart, mant, fexp, ldexp(0.75, 4))

    print("round={} {} trunc={} fract={} expm1={} log1p={} copysign={}",
          round(2.5), round(-2.5), trunc(-3.9),
          approx_eq(fract(-3.25), -0.25, 1.0e-12),
          approx_eq(expm1(1.0e-8), 1.0e-8, 1.0e-15),
          approx_eq(log1p(1.0e-8), 1.0e-8, 1.0e-15),
          copysign(4.5, -1.0))

    // f32 CRT bindings + wrappers
    var s32 = sqrtf(49.0)
    var p32 = powf(2.0, 5.0)
    print("f32={} {} {} {} {}",
          approx_eq_f32(s32, 7.0, 1.0e-5),
          approx_eq_f32(p32, 32.0, 1.0e-5),
          roundf(-2.5), truncf(-3.9), fabsf(-5.5))

    // Generics, interpolation, angles, integer math
    print("gen={} {} {} deg={} lerp={} smooth={}",
          min(10, -4), max(i64(7), i64(99)), clamp(150, 0, 100),
          approx_eq(rad_to_deg(deg_to_rad(180.0)), 180.0, 1.0e-11),
          lerp(10.0, 20.0, 0.25),
          smoothstep(0.0, 10.0, 5.0))

    print("int={} {} {} {} {} {} {} {}",
          gcd(48, -18), lcm(12, 18), pow_i64(3, 10),
          is_pow2(64), next_pow2(1000), next_pow2(0xFFFFFFFFFFFFFFFF),
          ilog2(1024), div_ceil_u64(17, 5))
}
'@
$math_test_expected = @(
    "pi32=true nan=true inf=true neg_inf=true fin=true"
    "sqrt=true pow=true sin2+cos2=true hypot=true cbrt=true exp2=true log2=true fmod=true"
    "modf=3.0 0.75 frexp=0.75 4 ldexp=12.0"
    "round=3.0 -3.0 trunc=-3.0 fract=true expm1=true log1p=true copysign=-4.5"
    "f32=true true -3.0 -3.0 5.5"
    "gen=-4 99 100 deg=true lerp=12.5 smooth=0.5"
    "int=6 36 59049 true 1024 0 10 4"
) -join "`n"
Test-RunOk   "phase21_std_math"      $math_test_code $math_test_expected
Test-RunLlvm "phase21_std_math_llvm" $math_test_code $math_test_expected

Test-CompileError "math_priv_crt_hidden" "import `"std/math.sb`"`nfn main() { print(_isnan(1.0)) }" "cannot access private"

# 31. Phase 22: Hardened & Expanded Standard Library (core, vec, map, set, deque, sort, str, io, fs, path, os, time, rand, thread, mem, math)
$stdlib_v2_code = @'
import "std/core.sb"
import "std/mem.sb"
import "std/vec.sb"
import "std/map.sb"
import "std/set.sb"
import "std/deque.sb"
import "std/sort.sb"
import "std/str.sb"
import "std/io.sb"
import "std/fs.sb"
import "std/path.sb"
import "std/os.sb"
import "std/time.sb"
import "std/thread.sb"
import "std/rand.sb"
import "std/math.sb"

fn test_file_io(path: str): Result[i64, IoError] {
    var f = file_create(path)?
    var n1 = f.write_str("hello ")?
    var n2 = f.write_str("antimony")?
    f.flush()?
    f.close()

    var sb: StringBuilder
    sb.init(32)
    defer sb.free()
    var got = read_file_all(path, &sb)?
    assert(sb.as_str() == "hello antimony", "read_file_all content")
    assert(got == n1 + n2, "read_file_all len")

    var f2 = file_open(path)?
    defer f2.close()
    var pos = f2.seek(.Start(6))?
    assert(pos == 6, "seek pos")
    var tail[8]: u8 = []
    var nr = f2.read(tail)?
    assert(nr == 8 && str(tail) == "antimony", "seek read")
    return .Ok(got)
}

fn main() {
    // core: Option, Result, swap
    var a = 10
    var b = 20
    swap(&a, &b)
    print("core={} {}", a, b)

    // Vec: extend_slice, insert, remove, swap_remove, try_get, first/last
    var v: Vec[i32]
    v.init(2)
    defer v.free()
    var seed[3]: i32 = [10, 20, 30]
    v.extend_slice(seed)
    v.insert(1, 15)
    var rm = v.remove(1)
    var sr = v.swap_remove(0)
    print("vec={} {} {} {} {}", rm, sr, v.get(0), v.try_get(99).is_none(), v.last().unwrap_or(-1))

    // HashMap: tombstone churn + get_ptr + take
    var m: HashMap[i64, i64]
    m.init(16)
    defer m.free()
    loop i in 0..i64(40) {
        m.put(i, i * 10)
        if i >= 10 {
            m.remove(i - 10)
        }
    }
    var vp = m.get_ptr(35)
    *vp = 999
    print("map={} {} {}", m.len, m.take(35).unwrap_or(0), m.contains(35))

    // HashSet + Deque
    var hs: HashSet[str]
    hs.init(8)
    defer hs.free()
    var ins1 = hs.insert("rust")
    var ins2 = hs.insert("rust")
    hs.insert("go")
    var rem1 = hs.remove("rust")
    print("set={} {} {} {} {}", ins1, ins2, rem1, hs.len, hs.contains("go"))

    var dq: Deque[i32]
    dq.init(4)
    defer dq.free()
    dq.push_back(2)
    dq.push_front(1)
    dq.push_back(3)
    dq.push_front(0)
    loop i in 4..12 {
        dq.push_back(i)
    }
    print("deque={} {} {} {}", dq.len, dq.pop_front().unwrap_or(-1), dq.pop_back().unwrap_or(-1), dq.get(0).unwrap_or(-1))

    // sort: lower_bound, upper_bound, O(N log N) sort_desc
    var arr[6]: i32 = [5, 2, 2, 8, 1, 2]
    sort(arr)
    var lb = lower_bound(arr, 2)
    var ub = upper_bound(arr, 2)
    sort_desc(arr)
    print("sort={} {} {} {}", lb, ub, arr[0], arr[5])

    // str: search, split_once, strict Result parsers, StringBuilder formatting
    var split_ok = false
    match str_split_once("key=val=extra", "=") {
        .Some(sp) { split_ok = sp.before == "key" && sp.after == "val=extra" }
        .None     { split_ok = false }
    }
    var sb: StringBuilder
    sb.init(32)
    defer sb.free()
    sb.append_replace("a-b-c", "-", "::")
    sb.append(" 0x")
    sb.append_hex(255)
    print("str={} {} {} {} {} {}",
          str_contains("antimony", "mony"),
          str_count("ababa", "ab"),
          split_ok,
          try_parse_i64(" -42 ").unwrap_or(0),
          try_parse_u64("18446744073709551616").is_err(),
          sb.as_str())

    // path + io + fs
    var pj: StringBuilder
    pj.init(32)
    defer pj.free()
    var joined = path_join(`C:\src`, `std\io.sb`, &pj)
    print("path={} {} {} {}",
          path_basename(`C:\src\main.sb`),
          path_dirname(`C:\src\main.sb`),
          path_extension(`C:\src\main.sb`),
          joined)

    var dir = `tests\tmp\phase22_fs_test`
    var f1  = `tests\tmp\phase22_fs_test\a.txt`
    var f2  = `tests\tmp\phase22_fs_test\b.txt`
    if !fs_exists(dir) {
        assert(fs_mkdir(dir).is_ok(), "mkdir")
    }
    var io_n = test_file_io(f1).unwrap_or(-1)
    assert(fs_copy(f1, f2).is_ok(), "copy")
    assert(fs_remove_file(f1).is_ok(), "rm f1")
    assert(fs_rename(f2, f1).is_ok(), "rename")
    assert(fs_remove_file(f1).is_ok(), "rm f1 final")
    assert(fs_rmdir(dir).is_ok(), "rmdir")
    print("fs={} {} {}", io_n, !fs_exists(dir), file_open(`tests\tmp\phase22_no_such_file.txt`).is_err())

    // rand + os + time
    var r1 = rng_from_seed(12345)
    var r2 = rng_from_seed(12345)
    var det = r1.next_u64() == r2.next_u64()
    var ri = r1.range_i64(10, 20)
    var shuf[4]: i32 = [1, 2, 3, 4]
    rng_shuffle(&r1, shuf)
    var rbytes[16]: u8 = []
    var cwdbuf[512]: u8 = []
    var sw = stopwatch_start()
    print("rand={} {} {} {} {}", det, ri >= 10 && ri < 20, os_random_bytes(rbytes), cwd_into(cwdbuf).is_some(), sw.elapsed_us() >= 0)
}
'@
$stdlib_v2_expected = @(
    "core=20 10"
    "vec=15 10 30 true 20"
    "map=10 999 false"
    "set=true false true 1 true"
    "deque=12 0 11 1"
    "sort=1 4 8 1"
    "str=true 2 true -42 true a::b::c 0xff"
    "path=main.sb C:\src .sb C:\src\std\io.sb"
    "fs=14 true true"
    "rand=true true true true true"
) -join "`n"
Test-RunOk   "phase22_stdlib_v2"      $stdlib_v2_code $stdlib_v2_expected
Test-RunLlvm "phase22_stdlib_v2_llvm" $stdlib_v2_code $stdlib_v2_expected

Test-CompileError "std_mem_priv_hidden"  "import `"std/mem.sb`"`nfn main() { print(GetProcessHeap()) }" "cannot access private"
Test-CompileError "std_io_priv_hidden"   "import `"std/io.sb`"`nfn main() { print(GetLastError()) }"    "cannot access private"
Test-CompileError "std_rand_priv_hidden" "import `"std/rand.sb`"`nfn main() { var x: u8 = 0`n print(BCryptGenRandom(0, &x, 1, 2)) }" "cannot access private"

# 32. Phase 23: std/process.sb (Child Processes & Pipes) and std/net.sb (Winsock2 TCP & UDP)
$phase23_code = @'
import "std/core.sb"
import "std/str.sb"
import "std/process.sb"
import "std/net.sb"
import "std/thread.sb"

struct TcpServerArg {
    listener: TcpListener
    ok: bool
}

fn tcp_server_worker(raw: *u8): u32 {
    var arg = ptr_cast(*TcpServerArg, raw)
    match arg.listener.accept() {
        .Ok(conn) {
            var c = conn
            defer c.close()
            var buf[64]: u8 = []
            match c.read_exact(buf[0..11]) {
                .Ok(_) {
                    if str(buf[0..11]) == "ping-client" {
                        match c.write_str("pong-server") {
                            .Ok(_)  { arg.ok = true }
                            .Err(_) { arg.ok = false }
                        }
                    }
                }
                .Err(_) { arg.ok = false }
            }
        }
        .Err(_) { arg.ok = false }
    }
    return 0
}

fn run_tcp_echo(): Result[bool, NetError] {
    var listener = tcp_bind(socket_addr(ipv4_localhost(), 0))?
    var addr = listener.local_addr()?

    var arg = TcpServerArg { listener: listener, ok: false }
    var th = spawn(tcp_server_worker, ptr_cast(*u8, &arg))

    var client = tcp_connect(addr)?
    defer client.close()
    client.set_nodelay(true)?
    client.set_read_timeout(3000)?
    client.write_str("ping-client")?
    client.shutdown_write()?

    var resp[11]: u8 = []
    client.read_exact(resp)?
    th.join()
    arg.listener.close()
    return .Ok(arg.ok && str(resp) == "pong-server")
}

fn run_udp_loopback(): Result[bool, NetError] {
    var srv = udp_bind(socket_addr(ipv4_localhost(), 0))?
    defer srv.close()
    srv.set_read_timeout(3000)?
    var srv_addr = srv.local_addr()?

    var cli = udp_bind(socket_addr(ipv4_localhost(), 0))?
    defer cli.close()
    cli.send_str_to("hello-udp", srv_addr)?

    var buf[64]: u8 = []
    var pkt = srv.recv_from(buf)?
    return .Ok(pkt.len == 9 && str(buf[0..pkt.len]) == "hello-udp" && pkt.from.ip.eq(ipv4_localhost()))
}

fn main() {
    assert(current_pid() > 0, "pid")
    var rc1 = process_run("cmd.exe /c exit /b 7").unwrap_or(99)
    var out: StringBuilder
    out.init(64)
    defer out.free()
    var rc2 = process_capture("cmd.exe /c echo hello-from-child", &out).unwrap_or(99)
    print("proc={} {} {}", rc1, rc2, str_trim(out.as_str()))

    var sa = socket_addr_parse("127.0.0.1:8080").unwrap_or(socket_addr(ipv4_any(), 0))
    var ipb: StringBuilder
    ipb.init(32)
    defer ipb.free()
    sa.ip.format_into(&ipb)
    var bad_addr = socket_addr_parse("999.0.0.1:80").is_err()
    print("addr={} {} {}", ipb.as_str(), sa.port, bad_addr)

    var tcp_ok = run_tcp_echo().unwrap_or(false)
    var udp_ok = run_udp_loopback().unwrap_or(false)
    print("net={} {}", tcp_ok, udp_ok)
}
'@
$phase23_expected = @(
    "proc=7 0 hello-from-child"
    "addr=127.0.0.1 8080 true"
    "net=true true"
) -join "`n"
Test-RunOk   "phase23_process_net"      $phase23_code $phase23_expected
Test-RunLlvm "phase23_process_net_llvm" $phase23_code $phase23_expected

Test-CompileError "std_process_priv_hidden" "import `"std/process.sb`"`nfn main() { print(GetCurrentProcessId()) }" "cannot access private"
Test-CompileError "std_net_priv_hidden"     "import `"std/net.sb`"`nfn main() { print(WSAGetLastError()) }"         "cannot access private"

# 33. Phase 24: std/bufio.sb (BufReader / BufWriter) and std/heap.sb (BinaryHeap / MinHeap)
$phase24_code = @'
import "std/core.sb"
import "std/str.sb"
import "std/io.sb"
import "std/fs.sb"
import "std/bufio.sb"
import "std/heap.sb"

fn test_bufio(path: str): Result[i64, IoError] {
    var wf = file_create(path)?
    var bw: BufWriter
    bw.init(&wf, 16)
    defer bw.free()
    bw.write_str("alpha\r\n")?
    bw.write_str("beta-long-line-exceeding-buffer\n")?
    bw.write_str("gamma")?
    bw.flush()?
    wf.close()

    var rf = file_open(path)?
    defer rf.close()
    var br: BufReader
    br.init(&rf, 12)
    defer br.free()

    var line: StringBuilder
    line.init(32)
    defer line.free()

    var count: i64 = 0
    var ok1 = br.read_line(&line)?
    assert(ok1 && line.as_str() == "alpha", "line 1")
    count += 1

    var ok2 = br.read_line(&line)?
    assert(ok2 && line.as_str() == "beta-long-line-exceeding-buffer", "line 2")
    count += 1

    var ok3 = br.read_line(&line)?
    assert(ok3 && line.as_str() == "gamma", "line 3")
    count += 1

    var ok4 = br.read_line(&line)?
    assert(!ok4, "eof")
    return .Ok(count)
}

fn main() {
    // 1. BufWriter + BufReader line-by-line with tiny buffers
    var p = `tests\tmp\phase24_bufio.txt`
    var lines = test_bufio(p).unwrap_or(-1)
    assert(fs_remove_file(p).is_ok(), "cleanup")
    print("bufio={}", lines)

    // 2. BinaryHeap (max-heap)
    var maxh: BinaryHeap[i32]
    maxh.init(4)
    defer maxh.free()
    var vals[6]: i32 = [3, 1, 9, 4, 7, 2]
    loop x in vals {
        maxh.push(x)
    }
    var a1 = maxh.pop().unwrap_or(-1)
    var a2 = maxh.pop().unwrap_or(-1)
    var a3 = maxh.peek().unwrap_or(-1)
    print("maxh={} {} {} {}", a1, a2, a3, maxh.len)

    // 3. MinHeap (min-heap)
    var minh: MinHeap[i32]
    minh.init(4)
    defer minh.free()
    loop x in vals {
        minh.push(x)
    }
    var b1 = minh.pop().unwrap_or(-1)
    var b2 = minh.pop().unwrap_or(-1)
    var b3 = minh.peek().unwrap_or(-1)
    print("minh={} {} {} {}", b1, b2, b3, minh.len)
}
'@
$phase24_expected = @(
    "bufio=3"
    "maxh=9 7 4 4"
    "minh=1 2 3 4"
) -join "`n"
Test-RunOk   "phase24_bufio_heap"      $phase24_code $phase24_expected
Test-RunLlvm "phase24_bufio_heap_llvm" $phase24_code $phase24_expected

Test-CompileError "std_bufio_priv_hidden" "import `"std/bufio.sb`"`nfn main() { print(DEFAULT_BUF_CAP) }" "cannot access private"

# 34. Phase 25: fs_read_dir, DNS resolve, std/encoding.sb, std/hash.sb, std/json.sb
$phase25_code = @'
import "std/core.sb"
import "std/str.sb"
import "std/vec.sb"
import "std/io.sb"
import "std/fs.sb"
import "std/net.sb"
import "std/encoding.sb"
import "std/hash.sb"
import "std/json.sb"

fn test_read_dir(): Result[i64, IoError] {
    var root = `tests\tmp\phase25_dir`
    var sub  = `tests\tmp\phase25_dir\sub`
    var f1   = `tests\tmp\phase25_dir\a.txt`
    var f2   = `tests\tmp\phase25_dir\b.txt`
    if !fs_exists(root) { fs_mkdir(root)? }
    if !fs_exists(sub)  { fs_mkdir(sub)? }
    write_file_all(f1, "hello")?
    write_file_all(f2, "world!")?

    var it = fs_read_dir(root)?
    defer it.close()
    var entry = DirEntry {}
    var files: i64 = 0
    var dirs: i64 = 0
    var bytes_sum: i64 = 0
    loop it.next(&entry)? {
        if entry.is_dir {
            assert(entry.name() == "sub", "subdir name")
            dirs += 1
        } else {
            assert(entry.name() == "a.txt" || entry.name() == "b.txt", "file name")
            files += 1
            bytes_sum += entry.size
        }
    }
    it.close()
    fs_remove_file(f1)?
    fs_remove_file(f2)?
    fs_rmdir(sub)?
    fs_rmdir(root)?
    assert(files == 2 && dirs == 1 && bytes_sum == 11, "dir counts")
    return .Ok(files + dirs)
}

fn main() {
    // 1. fs_read_dir
    var dcount = test_read_dir().unwrap_or(-1)
    print("dir={}", dcount)

    // 2. DNS resolve ("localhost" -> 127.0.0.1)
    var lh = dns_resolve("localhost").unwrap_or(ipv4_any())
    var lit = dns_resolve("127.0.0.1").unwrap_or(ipv4_any())
    print("dns={} {} {}", lh.eq(ipv4_localhost()), lit.eq(ipv4_localhost()), dns_resolve("").is_err())

    // 3. std/encoding.sb: Hex & Base64 RFC 4648 vectors
    var hb: StringBuilder
    hb.init(32)
    defer hb.free()
    hex_encode_str("Hi!", &hb)
    var hdec: Vec[u8]
    hdec.init(8)
    defer hdec.free()
    var hn = hex_decode("486921", &hdec).unwrap_or(-1)
    var hbad = hex_decode("abc", &hdec).is_err()

    var b64: StringBuilder
    b64.init(32)
    defer b64.free()
    base64_encode_str("foobar", &b64)
    var b64_f: StringBuilder
    b64_f.init(16)
    defer b64_f.free()
    base64_encode_str("f", &b64_f)
    var bdec: Vec[u8]
    bdec.init(16)
    defer bdec.free()
    var bn = base64_decode("Zm9vYmFy", &bdec).unwrap_or(-1)
    print("enc={} {} {} {} {} {} {}",
          hb.as_str(), hn, str(hdec.as_slice()), hbad,
          b64.as_str(), b64_f.as_str(), str(bdec.as_slice()))

    // 4. std/hash.sb: CRC32 + SHA-256 official NIST vectors
    var c32 = crc32_str("123456789")
    var d_empty = sha256_str("")
    var d_abc   = sha256_str("abc")
    var stream  = sha256_init()
    stream.update_str("abcdbcdecdefdefgefghfghighijhi")
    stream.update_str("jkijkljklmklmnlmnomnopnopq")
    var d_448   = stream.finalize()

    var s1: StringBuilder
    s1.init(64)
    defer s1.free()
    d_empty.to_hex(&s1)

    var s2: StringBuilder
    s2.init(64)
    defer s2.free()
    d_abc.to_hex(&s2)

    var s3: StringBuilder
    s3.init(64)
    defer s3.free()
    d_448.to_hex(&s3)

    print("hash={} {} {} {}",
          c32 == 0xCBF43926,
          s1.as_str() == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          s2.as_str() == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          s3.as_str() == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1")

    // 5. std/json.sb: parse, query, escapes, build, stringify, error handling
    var doc: JsonDoc
    doc.init()
    defer doc.free()
    var input = `{"name":"Antimony","ver":25,"pi":3.5,"ok":true,"nil":null,"esc":"a\nb\"\u0041","arr":[10,20,30]}`
    var root = json_parse(input, &doc).unwrap_or(-1)
    assert(root >= 0, "json root")

    var name_id = doc.get(root, "name").unwrap_or(-1)
    var ver_id  = doc.get(root, "ver").unwrap_or(-1)
    var pi_id   = doc.get(root, "pi").unwrap_or(-1)
    var ok_id   = doc.get(root, "ok").unwrap_or(-1)
    var nil_id  = doc.get(root, "nil").unwrap_or(-1)
    var esc_id  = doc.get(root, "esc").unwrap_or(-1)
    var arr_id  = doc.get(root, "arr").unwrap_or(-1)
    var elem1   = doc.at(arr_id, 1).unwrap_or(-1)

    print("json={} {} {} {} {} {} {}",
          doc.as_str(name_id).unwrap_or(""),
          doc.as_i64(ver_id).unwrap_or(0),
          doc.as_f64(pi_id).unwrap_or(0.0),
          doc.as_bool(ok_id).unwrap_or(false),
          doc.is_null(nil_id),
          doc.as_str(esc_id).unwrap_or("") == "a\nb\"A",
          doc.as_i64(elem1).unwrap_or(0))

    // Programmatic build + stringify + re-parse round-trip
    var bdoc: JsonDoc
    bdoc.init()
    defer bdoc.free()
    var obj = bdoc.new_object()
    bdoc.object_set(obj, "lang", bdoc.new_str("sb"))
    var nums = bdoc.new_array()
    bdoc.array_push(nums, bdoc.new_i64(1))
    bdoc.array_push(nums, bdoc.new_i64(2))
    bdoc.object_set(obj, "nums", nums)

    var jout: StringBuilder
    jout.init(64)
    defer jout.free()
    bdoc.stringify(obj, &jout)
    var bad_json1 = json_parse(`{"a": 1,} `, &doc).is_err()
    var bad_json2 = json_parse(`[1, 2] trailing`, &doc).is_err()
    print("jser={} {} {}", jout.as_str(), bad_json1, bad_json2)
}
'@
$phase25_expected = @(
    "dir=3"
    "dns=true true true"
    "enc=486921 3 Hi! true Zm9vYmFy Zg== foobar"
    "hash=true true true true"
    "json=Antimony 25 3.5 true true true 20"
    'jser={"lang":"sb","nums":[1,2]} true true'
) -join "`n"
Test-RunOk   "phase25_std_power"      $phase25_code $phase25_expected
Test-RunLlvm "phase25_std_power_llvm" $phase25_code $phase25_expected

Test-CompileError "phase25_fs_priv_hidden"   "import `"std/fs.sb`"`nfn main() { print(WIN32_ERR_NO_MORE_FILES) }" "cannot access private"
Test-CompileError "phase25_hash_priv_hidden" "import `"std/hash.sb`"`nfn main() { print(rotr32(1, 1)) }"           "cannot access private"
Test-CompileError "phase25_json_priv_hidden" "import `"std/json.sb`"`nfn main() { print(JSON_MAX_DEPTH) }"         "cannot access private"

# 35. Phase 26: CLI Tooling (--version, build, run, check, fmt)
if (Should-RunTest "phase26_cli_tooling") {
    # --version / -V / --help
    $ver = (& $sbc --version 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or $ver -notmatch '^sbc \d+\.\d+\.\d+') {
        throw "FAIL [phase26_cli_version]: unexpected --version output: $ver"
    }
    $help = (& $sbc --help 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or $help -notmatch 'sbc fmt' -or $help -notmatch 'sbc check') {
        throw "FAIL [phase26_cli_help]: unexpected --help output: $help"
    }

    # sbc check & sbc check --lib
    $chkLib = Join-Path $root "std\json.sb"
    $null = & $sbc check --lib $chkLib 2>&1
    if ($LASTEXITCODE -ne 0) { throw "FAIL [phase26_cli_check]: sbc check --lib std/json.sb failed" }
    $null = & $sbc check $chkLib 2>&1
    if ($LASTEXITCODE -eq 0) { throw "FAIL [phase26_cli_check]: sbc check without --lib should fail on library file" }

    # sbc build & sbc run
    $cliSb = Join-Path $tmp "phase26_cli_hello.sb"
    $cliExe = Join-Path $tmp "phase26_cli_hello.exe"
    Set-Content -Path $cliSb -Value "fn main() {`n    print(42)`n}`n" -NoNewline -Encoding UTF8
    $null = & $sbc check $cliSb 2>&1
    if ($LASTEXITCODE -ne 0) { throw "FAIL [phase26_cli_check]: sbc check failed on valid program" }
    $null = & $sbc build $cliSb -o $cliExe 2>&1
    if ($LASTEXITCODE -ne 0) { throw "FAIL [phase26_cli_build]: sbc build failed" }
    $runOut = ((& $sbc run $cliSb 2>$null) -join "`n").Trim()
    if ($LASTEXITCODE -ne 0 -or $runOut -ne "42") { throw "FAIL [phase26_cli_run]: expected '42', got '$runOut'" }

    $script:PassedCount++
    Write-Host "PASS [cli]           phase26_cli_tooling"
}

if (Should-RunTest "phase26_sbc_fmt") {
    $uglyPath = Join-Path $tmp "phase26_ugly.sb"
    $uglyCode = @"
import   "std/core.sb"


struct   Point{
x:i32
  y:i32
}

fn ( p : *Point ) move ( dx:i32,dy:i32 ) {
p.x+=dx
p.y+=dy   // shift y
}

fn  main( ){
var   pt=Point{x:1,y:-2}
pt.move(3,4)
var  arr[3]:i32=[10,20,30]
var s[]:const i32=arr[0..3]
var f:fn(i32,i32):bool=fn(a:i32,b:i32):bool{return a<b}
if  pt.x>0&&!f(5,2){
print("ok={}",s[1])
}else{
print("no")
}
loop var i=0;i<3;i+=1{
print(i)
}
}
"@
    $expectedFmt = @(
        'import "std/core.sb"'
        ''
        'struct Point {'
        '    x: i32'
        '    y: i32'
        '}'
        ''
        'fn (p: *Point) move(dx: i32, dy: i32) {'
        '    p.x += dx'
        '    p.y += dy // shift y'
        '}'
        ''
        'fn main() {'
        '    var pt = Point { x: 1, y: -2 }'
        '    pt.move(3, 4)'
        '    var arr[3]: i32 = [10, 20, 30]'
        '    var s[]: const i32 = arr[0..3]'
        '    var f: fn(i32, i32): bool = fn(a: i32, b: i32): bool { return a < b }'
        '    if pt.x > 0 && !f(5, 2) {'
        '        print("ok={}", s[1])'
        '    } else {'
        '        print("no")'
        '    }'
        '    loop var i = 0; i < 3; i += 1 {'
        '        print(i)'
        '    }'
        '}'
    ) -join "`n"
    Set-Content -Path $uglyPath -Value $uglyCode -Encoding UTF8

    # --check must fail on unformatted code
    $null = & $sbc fmt --check $uglyPath 2>&1
    if ($LASTEXITCODE -eq 0) { throw "FAIL [phase26_sbc_fmt]: --check should exit non-zero on unformatted file" }

    # -w formats in place
    $null = & $sbc fmt -w $uglyPath 2>&1
    if ($LASTEXITCODE -ne 0) { throw "FAIL [phase26_sbc_fmt]: fmt -w failed" }
    $actualFmt = (Get-Content -Path $uglyPath -Raw).Replace("`r`n", "`n").TrimEnd("`n")
    if ($actualFmt -ne $expectedFmt) {
        throw "FAIL [phase26_sbc_fmt]: formatted output mismatch:`n--- EXPECTED ---`n$expectedFmt`n--- ACTUAL ---`n$actualFmt"
    }

    # --check must now succeed (idempotence)
    $null = & $sbc fmt --check $uglyPath 2>&1
    if ($LASTEXITCODE -ne 0) { throw "FAIL [phase26_sbc_fmt]: --check failed after fmt -w (not idempotent)" }

    # Formatted code compiles and runs identically
    $fmtExe = Join-Path $tmp "phase26_ugly.exe"
    $null = & $sbc $uglyPath -o $fmtExe 2>&1
    if ($LASTEXITCODE -ne 0) { throw "FAIL [phase26_sbc_fmt]: formatted code failed to compile" }
    $fmtRun = ((& $fmtExe) -join "`n").Replace("`r`n", "`n").Trim()
    if ($LASTEXITCODE -ne 0 -or $fmtRun -ne "ok=20`n0`n1`n2") {
        throw "FAIL [phase26_sbc_fmt]: formatted executable wrong output: $fmtRun"
    }

    # --stdin mode
    $stdinOut = (($uglyCode | & $sbc fmt --stdin) -join "`n").Replace("`r`n", "`n").TrimEnd("`n")
    if ($LASTEXITCODE -ne 0 -or $stdinOut -ne $expectedFmt) {
        throw "FAIL [phase26_sbc_fmt]: --stdin output mismatch"
    }

    # Invalid syntax must be rejected by sbc fmt
    $badPath = Join-Path $tmp "phase26_bad_syntax.sb"
    Set-Content -Path $badPath -Value "fn main( { var x = 1 }" -Encoding UTF8
    $null = & $sbc fmt --check $badPath 2>&1
    if ($LASTEXITCODE -eq 0) { throw "FAIL [phase26_sbc_fmt]: fmt should reject syntax errors" }

    # Stress-test: every std/*.sb file formats idempotently and passes `sbc check --lib`
    $stdFmtDir = Join-Path $tmp "phase26_std_fmt"
    New-Item -ItemType Directory -Force -Path $stdFmtDir | Out-Null
    foreach ($sf in (Get-ChildItem (Join-Path $root "std\*.sb"))) {
        $dst = Join-Path $stdFmtDir $sf.Name
        Copy-Item $sf.FullName $dst -Force
        $null = & $sbc fmt -w $dst 2>&1
        if ($LASTEXITCODE -ne 0) { throw "FAIL [phase26_sbc_fmt]: fmt failed on $($sf.Name)" }
        $null = & $sbc fmt --check $dst 2>&1
        if ($LASTEXITCODE -ne 0) { throw "FAIL [phase26_sbc_fmt]: fmt not idempotent on $($sf.Name)" }
        $null = & $sbc check --lib $dst 2>&1
        if ($LASTEXITCODE -ne 0) { throw "FAIL [phase26_sbc_fmt]: formatted $($sf.Name) failed sbc check --lib" }
    }

    $script:PassedCount++
    Write-Host "PASS [fmt]           phase26_sbc_fmt"
}

# 36. Phase 27: Unbounded Definite-Assignment Bitset (100+ uninit locals) & Nested Generic Type Inference
$manyUninitDecls = (0..79 | ForEach-Object { "    var v$_`: i64" }) -join "`n"
$manyUninitAssign = (0..79 | ForEach-Object { "        v$_ = $_ + 1" }) -join "`n"
$manyUninitElse = (0..79 | ForEach-Object { "        v$_ = ($_ + 1) * 2" }) -join "`n"
$manyUninitSum = (0..79 | ForEach-Object { "    total += v$_" }) -join "`n"
$phase27_uninit_ok = @"
fn sum80(flag: bool): i64 {
$manyUninitDecls
    if flag {
$manyUninitAssign
    } else {
$manyUninitElse
    }
    var total: i64 = 0
$manyUninitSum
    return total
}

fn main() {
    print("{} {}", sum80(true), sum80(false))
}
"@
Test-RunOk   "phase27_unbounded_uninit"      $phase27_uninit_ok "3240 6480"
Test-RunLlvm "phase27_unbounded_uninit_llvm" $phase27_uninit_ok "3240 6480"

$phase27_uninit_err = @"
fn main() {
$manyUninitDecls
    var cond = true
    if cond {
        v75 = 10
    }
    print(v75)
}
"@
Test-CompileError "phase27_uninit_high_var_err" $phase27_uninit_err "may be read before it is assigned"

$phase27_nested_gen = @'
import "std/core.sb"
import "std/vec.sb"

struct Pair[A, B] {
    first: A
    second: B
}

fn vec_first_or[T](v: *const Vec[T], def: T): T {
    if v.len == 0 {
        return def
    }
    return v.get(0)
}

fn opt_unwrap_or[T](o: Option[T], def: T): T {
    match o {
        .Some(x) { return x }
        .None    { return def }
    }
}

fn res_ok_or[T, E](r: Result[T, E], def: T): T {
    match r {
        .Ok(x)  { return x }
        .Err(_) { return def }
    }
}

fn deep_extract[A, B](p: Pair[A, Option[B]], def_b: B): B {
    match p.second {
        .Some(b) { return b }
        .None    { return def_b }
    }
}

fn slice_opt_count[T](items[]: const Option[T]): i64 {
    var n: i64 = 0
    loop item in items {
        if item.is_some() {
            n += 1
        }
    }
    return n
}

fn pair_with_opt[T](x: T, o: Option[T]): T {
    match o {
        .Some(v) { return v }
        .None    { return x }
    }
}

fn main() {
    // Infer T = i64 from `*const Vec[i64]` while `0` is untyped
    var v: Vec[i64]
    v.init(4)
    defer v.free()
    v.push(4200000000)
    var r1 = vec_first_or(&v, 0)

    // Infer T = i64 from `Option[i64]` while `99` is untyped
    var o1: Option[i64] = .Some(77)
    var o2: Option[i64] = .None
    var r2 = opt_unwrap_or(o1, 99)
    var r3 = opt_unwrap_or(o2, 99)

    // Infer T = str, E = i32 from `Result[str, i32]`
    var res: Result[str, i32] = .Ok("nested")
    var r4 = res_ok_or(res, "fallback")

    // Infer A = str, B = i64 from nested `Pair[str, Option[i64]]`
    var dp = Pair[str, Option[i64]] { first: "k", second: .Some(12345678901) }
    var r5 = deep_extract(dp, 0)

    // Infer T = i32 from `[]const Option[i32]`
    var arr[3]: Option[i32] = [.Some(1), .None, .Some(3)]
    var r6 = slice_opt_count(arr)

    // Infer T = i64 from arg 0 while arg 1 uses `.Some(500)` inferred enum shorthand
    var r7 = pair_with_opt(i64(10), .Some(500))

    print("{} {} {} {} {} {} {}", r1, r2, r3, r4, r5, r6, r7)
}
'@
Test-RunOk   "phase27_nested_generic_infer"      $phase27_nested_gen "4200000000 77 99 nested 12345678901 2 500"
Test-RunLlvm "phase27_nested_generic_infer_llvm" $phase27_nested_gen "4200000000 77 99 nested 12345678901 2 500"

# 37. Phase 28: std/http.sb (HTTP/1.1 Client & Server) and examples/sbhttpd.sb
$phase28_http_code = @'
import "std/core.sb"
import "std/str.sb"
import "std/net.sb"
import "std/thread.sb"
import "std/http.sb"

struct MiniHttpSrv {
    listener: TcpListener
}

fn mini_http_worker(raw: *u8): u32 {
    var srv = ptr_cast(*MiniHttpSrv, raw)
    loop i in 0..2 {
        match srv.listener.accept() {
            .Ok(conn) {
                var s = conn
                defer s.close()
                var req: HttpRequest
                req.init()
                defer req.free()
                match http_read_request(&s, &req) {
                    .Ok(got) {
                        if !got { continue }
                        var res: HttpResponse
                        res.init(200)
                        defer res.free()
                        if req.method == "GET" && req.path == "/ping" {
                            res.add_header("X-Query", req.query)
                            res.set_text("pong")
                        } else if req.method == "POST" && req.path == "/upper" {
                            var ub: StringBuilder
                            ub.init(32)
                            defer ub.free()
                            ub.append_upper(req.body)
                            res.set_text(ub.as_str())
                        } else {
                            res.set_status(404)
                            res.set_text("nope")
                        }
                        http_write_response(&s, &res)
                    }
                    .Err(_) { }
                }
            }
            .Err(_) { break }
        }
    }
    return 0
}

fn main() {
    // 1. URL parsing & MIME types & chunked decoding
    var u1 = http_parse_url("http://example.com:8080/a/b?k=1").unwrap_or(HttpUrl {})
    var u2 = http_parse_url("http://localhost").unwrap_or(HttpUrl {})
    var bad_u = http_parse_url("ftp://example.com").is_err()
    var dec: StringBuilder
    dec.init(32)
    defer dec.free()
    var cn = http_decode_chunked("5\r\nHello\r\n6\r\n World\r\n0\r\n\r\n", &dec).unwrap_or(-1)
    print("url={} {} {} {} {} {} {} {}",
          u1.host, u1.port, u1.path, u2.port, u2.path, bad_u,
          http_mime_type(".json") == "application/json; charset=utf-8",
          cn == 11 && dec.as_str() == "Hello World")

    // 2. Live loopback HTTP/1.1 GET (with query + custom header) and POST
    var listener = tcp_bind(socket_addr(ipv4_localhost(), 0)).unwrap_or(TcpListener {})
    var port = listener.local_addr().unwrap_or(socket_addr(ipv4_localhost(), 0)).port
    var srv = MiniHttpSrv { listener: listener }
    var th = spawn(mini_http_worker, ptr_cast(*u8, &srv))

    var ub: StringBuilder
    ub.init(64)
    defer ub.free()
    var resp: HttpClientResponse
    resp.init()
    defer resp.free()

    ub.append("http://127.0.0.1:")
    ub.append_u64(u64(port))
    ub.append("/ping?x=42")
    var s1 = http_get(ub.as_str(), &resp).unwrap_or(-1)
    var qh = resp.header("x-query").unwrap_or("")
    var b1_ok = resp.body == "pong" && qh == "x=42"

    ub.clear()
    ub.append("http://127.0.0.1:")
    ub.append_u64(u64(port))
    ub.append("/upper")
    var s2 = http_post(ub.as_str(), "text/plain", "antimony", &resp).unwrap_or(-1)
    var b2_ok = resp.body == "ANTIMONY"

    th.join()
    srv.listener.close()
    print("http={} {} {} {}", s1, b1_ok, s2, b2_ok)
}
'@
$phase28_http_expected = @(
    "url=example.com 8080 /a/b?k=1 80 / true true true"
    "http=200 true 200 true"
) -join "`n"
Test-RunOk   "phase28_http_client_server"      $phase28_http_code $phase28_http_expected
Test-RunLlvm "phase28_http_client_server_llvm" $phase28_http_code $phase28_http_expected

Test-CompileError "phase28_http_priv_hidden" "import `"std/http.sb`"`nfn main() { print(HTTP_MAX_HEADER_BYTES) }" "cannot access private"

# End-to-end test for flagship examples/sbhttpd.sb (native x64 and --llvm)
$sbhttpdSrc    = Join-Path $root "examples\sbhttpd.sb"
$sbhttpdNative = Join-Path $tmp "sbhttpd_native.exe"
$sbhttpdLlvm   = Join-Path $tmp "sbhttpd_llvm.exe"
if (Should-RunTest "phase28_sbhttpd_native") {
    $comp = (& $sbc $sbhttpdSrc -o $sbhttpdNative 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0) { throw "FAIL [phase28_sbhttpd_native]: compile failed:`n$comp" }
    Push-Location $root
    try {
        $out = ((& $sbhttpdNative --selftest) -join "`n").Trim()
        if ($LASTEXITCODE -ne 0 -or $out -notmatch '^sbhttpd selftest passed: requests=6 statuses=200,200,400,200,403,404 elapsed_us=\d+$') {
            throw "FAIL [phase28_sbhttpd_native]: unexpected output: $out"
        }
    } finally { Pop-Location }
    $script:PassedCount++
    Write-Host "PASS [e2e]           phase28_sbhttpd_native"
}
if (Should-RunTest "phase28_sbhttpd_llvm" $true) {
    $comp = (& $sbc $sbhttpdSrc --llvm -o $sbhttpdLlvm 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0) { throw "FAIL [phase28_sbhttpd_llvm]: compile failed:`n$comp" }
    Push-Location $root
    try {
        $out = ((& $sbhttpdLlvm --selftest) -join "`n").Trim()
        if ($LASTEXITCODE -ne 0 -or $out -notmatch '^sbhttpd selftest passed: requests=6 statuses=200,200,400,200,403,404 elapsed_us=\d+$') {
            throw "FAIL [phase28_sbhttpd_llvm]: unexpected output: $out"
        }
    } finally { Pop-Location }
    $script:PassedCount++
    Write-Host "PASS [e2e]           phase28_sbhttpd_llvm"
}

# 38. Phase 29: Native Unit Test Runner (`sbc test`) & `std/testing.sb`
$phase29_unit_code = @'
import "std/core.sb"
import "std/str.sb"
import "std/testing.sb"

pub fn add_nums(a: i32, b: i32): i32 {
    return a + b
}

// Coexisting user main() should be ignored by `sbc test` (while still type-checked).
pub fn main() {
    print("user main should not run during sbc test")
    exit(99)
}

// Implicitly private test inside a `pub` module — white-box unit test!
fn test_math_ops() {
    assert_eq(add_nums(20, 22), 42, "add_nums")
    assert_ne(add_nums(1, 1), 3, "add_nums ne")
    assert_approx(3.14159, 3.1416, 0.001, "pi approx")
    assert_approx_f32(f32(1.5), f32(1.5001), f32(0.01), "f32 approx")
}

pub fn test_options_and_results() {
    var parsed = assert_ok(try_parse_i64(" -12345 "), "try_parse_i64")
    assert_eq(parsed, i64(-12345), "parsed value")
    assert_err(try_parse_i64("not_a_number"), "parse err")

    var o1: Option[str] = .Some("antimony")
    var o2: Option[str] = .None
    var s = assert_some(o1, "some str")
    assert_str_contains(s, "mony", "contains mony")
    assert_none(o2, "none opt")
    assert_true(true, "true")
    assert_false(false, "false")
}
'@

if (Should-RunTest "phase29_sbc_test") {
    $tfile = Join-Path $tmp "phase29_unit.sb"
    Set-Content -Path $tfile -Value $phase29_unit_code -Encoding UTF8

    # 1. Native run of all tests
    $out = (& $sbc test $tfile 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or $out -notmatch 'running 2 tests' -or
        $out -notmatch 'test test_math_ops \.\.\. ok' -or
        $out -notmatch 'test test_options_and_results \.\.\. ok' -or
        $out -notmatch 'test result: ok\. 2 passed; 0 failed') {
        throw "FAIL [phase29_sbc_test]: unexpected output:`n$out"
    }

    # 2. --filter matches subset
    $fout = (& $sbc test $tfile --filter math 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or $fout -notmatch 'running 1 test' -or
        $fout -notmatch 'test test_math_ops \.\.\. ok' -or
        $fout -match 'test_options_and_results') {
        throw "FAIL [phase29_sbc_test]: --filter mismatch:`n$fout"
    }

    # 3. --filter matching 0 tests exits 0 cleanly
    $zout = (& $sbc test $tfile --filter nonexistent_xyz 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or $zout -notmatch 'running 0 tests') {
        throw "FAIL [phase29_sbc_test]: 0-match filter failed:`n$zout"
    }

    # 4. Failing assertion returns non-zero with clear FAIL message
    $failFile = Join-Path $tmp "phase29_fail.sb"
    Set-Content -Path $failFile -Value "import `"std/testing.sb`"`nfn test_boom() {`n    assert_eq(1, 2, `"one equals two`")`n}" -Encoding UTF8
    $failOut = (& $sbc test $failFile 2>&1) -join "`n"
    if ($LASTEXITCODE -eq 0 -or $failOut -notmatch 'FAIL: one equals two \(expected 2, got 1\)') {
        throw "FAIL [phase29_sbc_test]: failing test did not report expected FAIL:`n$failOut"
    }

    # 5. Malformed test signature rejected
    $badSigFile = Join-Path $tmp "phase29_badsig.sb"
    Set-Content -Path $badSigFile -Value "fn test_bad(x: i32) {`n    print(x)`n}" -Encoding UTF8
    $badOut = (& $sbc test $badSigFile 2>&1) -join "`n"
    if ($LASTEXITCODE -eq 0 -or $badOut -notmatch "must have signature 'fn test_bad\(\)'") {
        throw "FAIL [phase29_sbc_test]: bad test signature not rejected:`n$badOut"
    }

    $script:PassedCount++
    Write-Host "PASS [test-runner]   phase29_sbc_test"
}

if (Should-RunTest "phase29_sbc_test_llvm" $true) {
    $tfile = Join-Path $tmp "phase29_unit.sb"
    Set-Content -Path $tfile -Value $phase29_unit_code -Encoding UTF8
    $lout = (& $sbc test $tfile --llvm 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or $lout -notmatch 'test result: ok\. 2 passed; 0 failed') {
        throw "FAIL [phase29_sbc_test_llvm]: unexpected output:`n$lout"
    }
    $script:PassedCount++
    Write-Host "PASS [test-llvm]     phase29_sbc_test_llvm"
}

# 39. Phase 31: Cross-Platform Linux x64 LLVM IR Target & Cross-Platform Unit Tests
if (Should-RunTest "phase31_linux_target_ir") {
    $linuxFfi = Join-Path $root "tests\linux_ffi_test.sb"
    $linuxLl  = Join-Path $tmp "phase31_linux_ffi.ll"
    $compOut = (& $sbc build $linuxFfi --target linux-x64 --emit-llvm -o $linuxLl 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or !(Test-Path $linuxLl)) {
        throw "FAIL [phase31_linux_target_ir]: --target linux-x64 --emit-llvm failed:`n$compOut"
    }
    $ll = Get-Content -Path $linuxLl -Raw
    if ($ll -notmatch 'target triple = "x86_64-pc-linux-gnu"' -or
        $ll -notmatch 'target datalayout = "e-m:e-' -or
        $ll -notmatch 'declare i64 @write\(i32, ptr, i64\)' -or
        $ll -notmatch 'declare void @_exit\(i32\)' -or
        $ll -notmatch 'call ptr @dlopen\(' -or
        $ll -notmatch 'call ptr @dlsym\(') {
        throw "FAIL [phase31_linux_target_ir]: emitted Linux LLVM IR missing required System V / POSIX runtime ops"
    }
    if ($ll -match '@GetStdHandle|@WriteFile|@ExitProcess|@LoadLibraryA') {
        throw "FAIL [phase31_linux_target_ir]: emitted Linux LLVM IR unexpectedly contains Win32 symbols"
    }

    # Verify cross-platform tests/linux_test.sb runs cleanly via `sbc test` on Windows too
    $linuxUnit = Join-Path $root "tests\linux_test.sb"
    $tout = (& $sbc test $linuxUnit 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or $tout -notmatch 'test result: ok\. 10 passed; 0 failed') {
        throw "FAIL [phase31_linux_target_ir]: tests/linux_test.sb failed:`n$tout"
    }

    $script:PassedCount++
    Write-Host "PASS [cross-target]  phase31_linux_target_ir"
}

# 40. Phase 32: Cross-Platform Standard Library PAL (17 std/ modules on Linux x64)
if (Should-RunTest "phase32_linux_stdlib_pal") {
    $crossMods = @(
        "core", "mem", "vec", "map", "set", "deque", "heap", "sort",
        "str", "path", "math", "time", "rand", "encoding", "hash", "json", "testing"
    )
    foreach ($m in $crossMods) {
        $mp = Join-Path $root "std\$m.sb"
        $cout = (& $sbc check --lib --target linux-x64 $mp 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0) {
            throw "FAIL [phase32_linux_stdlib_pal]: sbc check --lib --target linux-x64 std/$m.sb failed:`n$cout"
        }
    }

    # Check formatting of all std/pal/*.sb files
    $palFiles = Get-ChildItem -Path (Join-Path $root "std\pal") -Filter "*.sb" | ForEach-Object { $_.FullName }
    $fout = (& $sbc fmt --check @palFiles 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0) {
        throw "FAIL [phase32_linux_stdlib_pal]: sbc fmt --check std/pal/*.sb failed:`n$fout"
    }

    # Emit Linux x64 LLVM IR exercising mem, vec, map, str, path, math, time, rand, hash, json
    $p32Src = Join-Path $tmp "phase32_linux_std.sb"
    $p32Ll  = Join-Path $tmp "phase32_linux_std.ll"
    $p32Code = @'
import "std/core.sb"
import "std/mem.sb"
import "std/vec.sb"
import "std/map.sb"
import "std/set.sb"
import "std/deque.sb"
import "std/heap.sb"
import "std/sort.sb"
import "std/str.sb"
import "std/path.sb"
import "std/math.sb"
import "std/time.sb"
import "std/rand.sb"
import "std/encoding.sb"
import "std/hash.sb"
import "std/json.sb"
import "std/testing.sb"

fn main() {
    var v: Vec[i64]
    v.init(4)
    defer v.free()
    v.push(i64(sqrt(144.0)))
    v.push(i64(hypot(3.0, 4.0)))
    var t0 = ticks_ms()
    var sw = stopwatch_start()
    var r = os_random_u64()
    var dig = sha256_str("abc")
    var doc: JsonDoc
    doc.init()
    defer doc.free()
    var _ = json_parse(`{"ok":true}`, &doc)
    var ok = !is_nan(1.0) && is_finite(1.0) && (sw.elapsed_us() >= 0) && (t0 >= 0)
    print("{} {} {} {}", v.len, dig.bytes[0], r & 1, ok)
}
'@
    Set-Content -Path $p32Src -Value $p32Code -Encoding UTF8
    $compOut = (& $sbc build $p32Src --target linux-x64 --emit-llvm -o $p32Ll 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or !(Test-Path $p32Ll)) {
        throw "FAIL [phase32_linux_stdlib_pal]: Linux LLVM IR emission failed:`n$compOut"
    }
    $ll = Get-Content -Path $p32Ll -Raw
    if ($ll -notmatch 'target triple = "x86_64-pc-linux-gnu"' -or
        $ll -notmatch 'libc\.so\.6' -or
        $ll -notmatch 'libm\.so\.6') {
        throw "FAIL [phase32_linux_stdlib_pal]: emitted Linux LLVM IR missing expected POSIX/glibc/libm targets"
    }
    if ($ll -match 'kernel32\.dll|msvcrt\.dll|bcrypt\.dll|LoadLibraryA|GetProcAddress') {
        throw "FAIL [phase32_linux_stdlib_pal]: emitted Linux LLVM IR leaked Windows DLL symbols"
    }

    # If Clang is installed, cross-compile emitted Linux IR to an ELF64 object file and verify ELF magic
    $clangExe = $null
    if (Test-Path "C:\Program Files\LLVM\bin\clang.exe") {
        $clangExe = "C:\Program Files\LLVM\bin\clang.exe"
    } else {
        $cmd = Get-Command clang -ErrorAction SilentlyContinue
        if ($cmd) { $clangExe = $cmd.Source }
    }
    if ($clangExe) {
        $p32Obj = Join-Path $tmp "phase32_linux_std.o"
        $clOut = (& $clangExe -O3 -c --target=x86_64-pc-linux-gnu $p32Ll -o $p32Obj 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0 -or !(Test-Path $p32Obj)) {
            throw "FAIL [phase32_linux_stdlib_pal]: clang cross-compilation of Linux IR failed:`n$clOut"
        }
        $hdr = [System.IO.File]::ReadAllBytes($p32Obj)
        if ($hdr.Length -lt 4 -or $hdr[0] -ne 0x7F -or $hdr[1] -ne 0x45 -or $hdr[2] -ne 0x4C -or $hdr[3] -ne 0x46) {
            throw "FAIL [phase32_linux_stdlib_pal]: clang output does not have ELF magic bytes"
        }
    }

    # Verify tests/linux_test.sb passes on Windows LLVM -O3 backend too
    if (!$Quick -and $clangExe) {
        $linuxUnit = Join-Path $root "tests\linux_test.sb"
        $lout = (& $sbc test $linuxUnit --llvm 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0 -or $lout -notmatch 'test result: ok\. 10 passed; 0 failed') {
            throw "FAIL [phase32_linux_stdlib_pal]: tests/linux_test.sb --llvm failed:`n$lout"
        }
    }

    $script:PassedCount++
    Write-Host "PASS [linux-pal]     phase32_linux_stdlib_pal"
}

# 41. Phase 33: Cross-Platform I/O, BufIO, FS, and OS PAL (21 std/ modules + examples/sbwc.sb on Linux x64)
if (Should-RunTest "phase33_linux_io_fs_os_pal") {
    $ioMods = @("io", "bufio", "fs", "os")
    foreach ($m in $ioMods) {
        $mp = Join-Path $root "std\$m.sb"
        $cout = (& $sbc check --lib --target linux-x64 $mp 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0) {
            throw "FAIL [phase33_linux_io_fs_os_pal]: sbc check --lib --target linux-x64 std/$m.sb failed:`n$cout"
        }
    }

    # Emit Linux x64 LLVM IR for real CLI app examples/sbwc.sb
    $sbwcPath = Join-Path $root "examples\sbwc.sb"
    $sbwcLl   = Join-Path $tmp "phase33_sbwc_linux.ll"
    $compOut = (& $sbc build $sbwcPath --target linux-x64 --emit-llvm -o $sbwcLl 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or !(Test-Path $sbwcLl)) {
        throw "FAIL [phase33_linux_io_fs_os_pal]: Linux LLVM IR emission for examples/sbwc.sb failed:`n$compOut"
    }
    $ll = Get-Content -Path $sbwcLl -Raw
    if ($ll -notmatch 'target triple = "x86_64-pc-linux-gnu"' -or $ll -notmatch 'libc\.so\.6') {
        throw "FAIL [phase33_linux_io_fs_os_pal]: sbwc Linux IR missing x86_64-pc-linux-gnu / libc.so.6"
    }
    if ($ll -match 'kernel32\.dll|msvcrt\.dll|bcrypt\.dll|LoadLibraryA|GetProcAddress') {
        throw "FAIL [phase33_linux_io_fs_os_pal]: sbwc Linux IR leaked Windows DLL symbols"
    }

    # Emit Linux x64 LLVM IR exercising io, bufio, fs (incl. fs_read_dir), and os
    $p33Src = Join-Path $tmp "phase33_linux_fs_os.sb"
    $p33Ll  = Join-Path $tmp "phase33_linux_fs_os.ll"
    $p33Code = @'
import "std/io.sb"
import "std/bufio.sb"
import "std/fs.sb"
import "std/os.sb"

fn main() {
    var buf[256]: u8 = []
    var c = cwd_into(buf)
    var g = getenv_str("PATH", buf)
    var ac = arg_count()
    var a0 = arg_at(0)
    var r1 = fs_mkdir("/tmp/sb_p33")
    var r2 = write_file_all("/tmp/sb_p33/a.txt", "hi\n")
    var r3 = fs_copy("/tmp/sb_p33/a.txt", "/tmp/sb_p33/b.txt")
    var r4 = fs_rename("/tmp/sb_p33/b.txt", "/tmp/sb_p33/c.txt")
    match fs_read_dir("/tmp/sb_p33") {
        .Ok(it) {
            var iter = it
            var e = DirEntry {}
            var rn = iter.next(&e)
            iter.close()
        }
        .Err(_) { }
    }
    match file_open("/tmp/sb_p33/a.txt") {
        .Ok(f) {
            var rf = f
            var br: BufReader
            br.init(&rf, 16)
            var line: StringBuilder
            line.init(16)
            var rl = br.read_line(&line)
            line.free()
            br.free()
            rf.close()
        }
        .Err(_) { }
    }
    var r5 = fs_remove_file("/tmp/sb_p33/a.txt")
    var r6 = fs_remove_file("/tmp/sb_p33/c.txt")
    var r7 = fs_rmdir("/tmp/sb_p33")
    print("{} {}", ac, len(a0))
}
'@
    Set-Content -Path $p33Src -Value $p33Code -Encoding UTF8
    $comp2 = (& $sbc build $p33Src --target linux-x64 --emit-llvm -o $p33Ll 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or !(Test-Path $p33Ll)) {
        throw "FAIL [phase33_linux_io_fs_os_pal]: Linux IR emission for io/bufio/fs/os failed:`n$comp2"
    }
    $ll2 = Get-Content -Path $p33Ll -Raw
    if ($ll2 -notmatch 'libc\.so\.6' -or $ll2 -notmatch 'opendir' -or $ll2 -notmatch 'readdir') {
        throw "FAIL [phase33_linux_io_fs_os_pal]: emitted Linux IR missing expected POSIX fs/os symbols"
    }
    if ($ll2 -match 'kernel32\.dll|msvcrt\.dll|FindFirstFileA|CreateFileA|GetEnvironmentVariableA') {
        throw "FAIL [phase33_linux_io_fs_os_pal]: emitted Linux IR leaked Windows API symbols"
    }

    # Cross-compile both Linux IR files to ELF64 object files if Clang is available
    $clangExe = $null
    if (Test-Path "C:\Program Files\LLVM\bin\clang.exe") {
        $clangExe = "C:\Program Files\LLVM\bin\clang.exe"
    } else {
        $cmd = Get-Command clang -ErrorAction SilentlyContinue
        if ($cmd) { $clangExe = $cmd.Source }
    }
    if ($clangExe) {
        foreach ($irFile in @($sbwcLl, $p33Ll)) {
            $objFile = [System.IO.Path]::ChangeExtension($irFile, ".o")
            $clOut = (& $clangExe -O3 -c --target=x86_64-pc-linux-gnu $irFile -o $objFile 2>&1) -join "`n"
            if ($LASTEXITCODE -ne 0 -or !(Test-Path $objFile)) {
                throw "FAIL [phase33_linux_io_fs_os_pal]: clang cross-compile failed for ${irFile}:`n$clOut"
            }
            $hdr = [System.IO.File]::ReadAllBytes($objFile)
            if ($hdr.Length -lt 4 -or $hdr[0] -ne 0x7F -or $hdr[1] -ne 0x45 -or $hdr[2] -ne 0x4C -or $hdr[3] -ne 0x46) {
                throw "FAIL [phase33_linux_io_fs_os_pal]: output $objFile does not have ELF magic bytes"
            }
        }
    }

    $script:PassedCount++
    Write-Host "PASS [linux-io]      phase33_linux_io_fs_os_pal"
}

# 42. Phase 34: Complete 25/25 Cross-Platform Stdlib (thread, process, net, http + examples/sbhttpd.sb on Linux x64)
if (Should-RunTest "phase34_linux_full_stdlib_pal") {
    $allStd = Get-ChildItem -Path (Join-Path $root "std") -Filter "*.sb"
    if ($allStd.Count -lt 25) {
        throw "FAIL [phase34_linux_full_stdlib_pal]: expected at least 25 std/*.sb modules, found $($allStd.Count)"
    }
    foreach ($sf in $allStd) {
        $cout = (& $sbc check --lib --target linux-x64 $sf.FullName 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0) {
            throw "FAIL [phase34_linux_full_stdlib_pal]: sbc check --lib --target linux-x64 $($sf.Name) failed:`n$cout"
        }
    }

    # Emit Linux x64 LLVM IR for flagship multithreaded HTTP server examples/sbhttpd.sb
    $httpdPath = Join-Path $root "examples\sbhttpd.sb"
    $httpdLl   = Join-Path $tmp "phase34_sbhttpd_linux.ll"
    $compOut = (& $sbc build $httpdPath --target linux-x64 --emit-llvm -o $httpdLl 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or !(Test-Path $httpdLl)) {
        throw "FAIL [phase34_linux_full_stdlib_pal]: Linux IR emission for examples/sbhttpd.sb failed:`n$compOut"
    }
    $ll = Get-Content -Path $httpdLl -Raw
    if ($ll -notmatch 'target triple = "x86_64-pc-linux-gnu"' -or
        $ll -notmatch 'libc\.so\.6' -or
        $ll -notmatch 'pthread_create' -or
        $ll -notmatch 'getaddrinfo') {
        throw "FAIL [phase34_linux_full_stdlib_pal]: sbhttpd Linux IR missing POSIX pthread/socket/DNS symbols"
    }
    if ($ll -match 'kernel32\.dll|ws2_32\.dll|msvcrt\.dll|bcrypt\.dll|WSAStartup|CreateThread|CreateProcessA') {
        throw "FAIL [phase34_linux_full_stdlib_pal]: sbhttpd Linux IR leaked Windows API symbols"
    }

    # Emit Linux x64 LLVM IR for std/process.sb (fork/execv/waitpid/pipe/kill)
    $p34ProcSrc = Join-Path $tmp "phase34_linux_proc.sb"
    $p34ProcLl  = Join-Path $tmp "phase34_linux_proc.ll"
    $p34ProcCode = @'
import "std/process.sb"
import "std/str.sb"

fn main() {
    var pid = current_pid()
    var out: StringBuilder
    out.init(32)
    defer out.free()
    var r1 = process_capture("echo ok", &out)
    match process_spawn("sleep 1") {
        .Ok(ch) {
            var c = ch
            var tw = c.try_wait()
            var kl = c.kill(9)
            var wt = c.wait()
        }
        .Err(_) { }
    }
    print("{}", pid)
}
'@
    Set-Content -Path $p34ProcSrc -Value $p34ProcCode -Encoding UTF8
    $comp2 = (& $sbc build $p34ProcSrc --target linux-x64 --emit-llvm -o $p34ProcLl 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or !(Test-Path $p34ProcLl)) {
        throw "FAIL [phase34_linux_full_stdlib_pal]: Linux IR emission for std/process.sb failed:`n$comp2"
    }
    $ll2 = Get-Content -Path $p34ProcLl -Raw
    if ($ll2 -notmatch 'fork' -or $ll2 -notmatch 'execv' -or $ll2 -notmatch 'waitpid' -or $ll2 -notmatch 'dup2') {
        throw "FAIL [phase34_linux_full_stdlib_pal]: process Linux IR missing POSIX fork/execv/waitpid/dup2"
    }
    if ($ll2 -match 'kernel32\.dll|CreateProcessA|CreatePipe|TerminateProcess') {
        throw "FAIL [phase34_linux_full_stdlib_pal]: process Linux IR leaked Windows API symbols"
    }

    # Cross-compile both Linux IR files to ELF64 objects with Clang
    $clangExe = $null
    if (Test-Path "C:\Program Files\LLVM\bin\clang.exe") {
        $clangExe = "C:\Program Files\LLVM\bin\clang.exe"
    } else {
        $cmd = Get-Command clang -ErrorAction SilentlyContinue
        if ($cmd) { $clangExe = $cmd.Source }
    }
    if ($clangExe) {
        foreach ($irFile in @($httpdLl, $p34ProcLl)) {
            $objFile = [System.IO.Path]::ChangeExtension($irFile, ".o")
            $clOut = (& $clangExe -O3 -c --target=x86_64-pc-linux-gnu $irFile -o $objFile 2>&1) -join "`n"
            if ($LASTEXITCODE -ne 0 -or !(Test-Path $objFile)) {
                throw "FAIL [phase34_linux_full_stdlib_pal]: clang cross-compile failed for ${irFile}:`n$clOut"
            }
            $hdr = [System.IO.File]::ReadAllBytes($objFile)
            if ($hdr.Length -lt 4 -or $hdr[0] -ne 0x7F -or $hdr[1] -ne 0x45 -or $hdr[2] -ne 0x4C -or $hdr[3] -ne 0x46) {
                throw "FAIL [phase34_linux_full_stdlib_pal]: output $objFile does not have ELF magic bytes"
            }
        }
    }

    $script:PassedCount++
    Write-Host "PASS [linux-25/25]   phase34_linux_full_stdlib_pal"
}

# 43. Phase 35: Built-in Native Language Server (`sbc lsp`) JSON-RPC 2.0 Integration Test
if (Should-RunTest "phase35_sbc_lsp") {
    $nodeCmd = Get-Command node -ErrorAction SilentlyContinue
    if (!$nodeCmd) {
        Write-Host "SKIP [lsp]           phase35_sbc_lsp (node not found on PATH)"
    } else {
        $lspScript = Join-Path $root "tests\test_lsp.js"
        $lspOut = (& $nodeCmd.Source $lspScript $sbc 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0 -or $lspOut -notmatch 'LSP integration tests passed') {
            throw "FAIL [phase35_sbc_lsp]: sbc lsp integration test failed:`n$lspOut"
        }
        $extJs = Join-Path $root "editors\vscode\extension.js"
        $chkOut = (& $nodeCmd.Source --check $extJs 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0) {
            throw "FAIL [phase35_sbc_lsp]: VS Code extension.js syntax check failed:`n$chkOut"
        }
        $script:PassedCount++
        Write-Host "PASS [lsp]           phase35_sbc_lsp"
    }
}

# 44. Phase 36: Project Manifest (`sb.toml`), `sbc init`, Package Dependencies & Multi-File `sbc test`
if (Should-RunTest "phase36_project_and_multi_test") {
    $ws = Join-Path $tmp "phase36_ws"
    if (Test-Path $ws) { Remove-Item -Recurse -Force $ws }
    New-Item -ItemType Directory -Force -Path $ws | Out-Null

    # 1. Create a local library dependency `mylib`
    $libSrc = Join-Path $ws "mylib\src"
    New-Item -ItemType Directory -Force -Path $libSrc | Out-Null
    Set-Content -Path (Join-Path $libSrc "calc.sb") -Value @'
pub fn triple(x: i64): i64 {
    return x * 3
}
'@ -Encoding UTF8

    # 2. Scaffold a new project with `sbc init`
    $appDir = Join-Path $ws "demo_app"
    $initOut = (& $sbc init $appDir 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or !(Test-Path (Join-Path $appDir "sb.toml")) -or
        !(Test-Path (Join-Path $appDir "src\main.sb")) -or !(Test-Path (Join-Path $appDir "tests\main_test.sb"))) {
        throw "FAIL [phase36_project_and_multi_test]: sbc init failed:`n$initOut"
    }

    # 3. Verify default generated project builds, checks, formats, runs, and tests with NO file arguments
    Push-Location $appDir
    try {
        $chk = (& $sbc check 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0) { throw "FAIL [phase36]: sbc check failed:`n$chk" }

        $fmt = (& $sbc fmt --check 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0) { throw "FAIL [phase36]: sbc fmt --check failed:`n$fmt" }

        $runOut = (& $sbc run 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0 -or $runOut -notmatch 'Hello from demo_app! 2 \+ 3 = 5') {
            throw "FAIL [phase36]: sbc run failed:`n$runOut"
        }

        $tstOut = (& $sbc test 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0 -or $tstOut -notmatch 'summary: 1 test file passed, 0 failed \(1 test\)') {
            throw "FAIL [phase36]: sbc test failed:`n$tstOut"
        }

        # 4. Wire `[dependencies]` (`mylib = { path = "../mylib/src" }`), custom `out`, and a 2nd test file
        Set-Content -Path (Join-Path $appDir "sb.toml") -Value @'
[package]
name = "demo_app"
version = "0.1.0"
entry = "src/main.sb"
out = "build/demo_app"
test_dir = "tests"

[paths]
include = ["src"]

[dependencies]
mylib = { path = "../mylib/src" }
'@ -Encoding UTF8

        Set-Content -Path (Join-Path $appDir "src\main.sb") -Value @'
import "mylib/calc.sb"

pub fn add(a: i64, b: i64): i64 {
    return a + b
}

fn main() {
    print("triple_sum={}", triple(add(4, 5)))
}
'@ -Encoding UTF8

        Set-Content -Path (Join-Path $appDir "tests\extra_test.sb") -Value @'
import "mylib/calc.sb"
import "std/testing.sb"

fn test_triple_dep() {
    assert_eq(triple(7), i64(21), "mylib triple")
}
'@ -Encoding UTF8

        # Build from nested `src/` subdir to verify ancestor `sb.toml` discovery + custom `build/demo_app.exe`
        Push-Location (Join-Path $appDir "src")
        try {
            $bOut = (& $sbc build 2>&1) -join "`n"
            if ($LASTEXITCODE -ne 0 -or !(Test-Path (Join-Path $appDir "build\demo_app.exe"))) {
                throw "FAIL [phase36]: ancestor sbc build failed:`n$bOut"
            }
            $exeOut = (& (Join-Path $appDir "build\demo_app.exe") 2>&1) -join "`n"
            if ($LASTEXITCODE -ne 0 -or $exeOut.Trim() -ne "triple_sum=27") {
                throw "FAIL [phase36]: built demo_app.exe output mismatch: '$exeOut'"
            }
        } finally {
            Pop-Location
        }

        # Multi-file `sbc test` (no args) discovers both main_test.sb and extra_test.sb
        $mtOut = (& $sbc test 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0 -or $mtOut -notmatch 'summary: 2 test files passed, 0 failed \(2 tests\)') {
            throw "FAIL [phase36]: multi-file sbc test failed:`n$mtOut"
        }

        # Directory-argument `sbc test tests`
        $dtOut = (& $sbc test tests 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0 -or $dtOut -notmatch 'summary: 2 test files passed, 0 failed \(2 tests\)') {
            throw "FAIL [phase36]: sbc test tests failed:`n$dtOut"
        }
    } finally {
        Pop-Location
    }

    $script:PassedCount++
    Write-Host "PASS [project]       phase36_project_and_multi_test"
}

# 45. Phase 37: Built-in Compiler Documentation Generator (`sbc doc`)
if (Should-RunTest "phase37_sbc_doc") {
    # 1. Single-file Markdown to stdout (`std/vec.sb`)
    $vecMd = (& $sbc doc (Join-Path $root "std\vec.sb") --format md 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or
        $vecMd -notmatch '# Module `vec`' -or
        $vecMd -notmatch 'pub struct Vec\[T\]' -or
        $vecMd -notmatch 'pub fn \(v: \*Vec\[T\]\) push\(val: T\)') {
        throw "FAIL [phase37_sbc_doc]: single-file Markdown output invalid:`n$vecMd"
    }

    # 2. Full 25-module `std/` offline HTML site with search index
    $htmlOut = Join-Path $tmp "phase37_html_docs"
    if (Test-Path $htmlOut) { Remove-Item -Recurse -Force $htmlOut }
    $genHtml = (& $sbc doc (Join-Path $root "std") -o $htmlOut --format html --title "Antimony Standard Library" 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or !(Test-Path (Join-Path $htmlOut "index.html"))) {
        throw "FAIL [phase37_sbc_doc]: HTML std/ doc generation failed:`n$genHtml"
    }
    $htmlFiles = Get-ChildItem -Path $htmlOut -Filter "*.html"
    if ($htmlFiles.Count -lt 26) {
        throw "FAIL [phase37_sbc_doc]: expected 26 HTML files (index + 25 std modules), got $($htmlFiles.Count)"
    }
    $idxHtml = Get-Content -Path (Join-Path $htmlOut "index.html") -Raw
    if ($idxHtml -notmatch 'Antimony Standard Library' -or $idxHtml -notmatch 'window\.SB_INDEX=' -or $idxHtml -notmatch 'json\.html') {
        throw "FAIL [phase37_sbc_doc]: index.html missing expected title, search index, or module links"
    }
    $jsonHtml = Get-Content -Path (Join-Path $htmlOut "json.html") -Raw
    if ($jsonHtml -notmatch 'JsonDoc' -or $jsonHtml -notmatch 'json_parse' -or $jsonHtml -match 'JSON_MAX_DEPTH') {
        throw "FAIL [phase37_sbc_doc]: json.html missing public API or leaked private symbol JSON_MAX_DEPTH"
    }

    # 3. Multi-module Markdown directory output
    $mdOut = Join-Path $tmp "phase37_md_docs"
    if (Test-Path $mdOut) { Remove-Item -Recurse -Force $mdOut }
    $genMd = (& $sbc doc (Join-Path $root "std") -o $mdOut --format md 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or !(Test-Path (Join-Path $mdOut "INDEX.md")) -or !(Test-Path (Join-Path $mdOut "http.md"))) {
        throw "FAIL [phase37_sbc_doc]: Markdown directory output failed:`n$genMd"
    }

    # 4. Argument-free `sbc doc` inside a `sb.toml` project
    $docProj = Join-Path $tmp "phase37_doc_proj"
    if (Test-Path $docProj) { Remove-Item -Recurse -Force $docProj }
    $null = & $sbc init $docProj 2>&1
    Push-Location $docProj
    try {
        $pDoc = (& $sbc doc 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0 -or !(Test-Path (Join-Path $docProj "docs_out\index.html")) -or
            !(Test-Path (Join-Path $docProj "docs_out\main.html"))) {
            throw "FAIL [phase37_sbc_doc]: argument-free sbc doc in project failed:`n$pDoc"
        }
    } finally {
        Pop-Location
    }

    $script:PassedCount++
    Write-Host "PASS [doc]           phase37_sbc_doc"
}

# 46. Phase 38: Full macOS arm64 & x64 Target Support (25/25 std/ + Mach-O 64-bit Cross-Compilation)
if (Should-RunTest "phase38_macos_arm64_x64") {
    # 1. Type-check all 25 std/*.sb modules for macos-arm64
    $allStd = Get-ChildItem -Path (Join-Path $root "std") -Filter "*.sb"
    foreach ($sf in $allStd) {
        $cout = (& $sbc check --lib --target macos-arm64 $sf.FullName 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0) {
            throw "FAIL [phase38_macos_arm64_x64]: sbc check --lib --target macos-arm64 $($sf.Name) failed:`n$cout"
        }
    }

    # 2. Check formatting of all std/pal/*_macos.sb shims
    $macPals = Get-ChildItem -Path (Join-Path $root "std\pal") -Filter "*_macos.sb" | ForEach-Object { $_.FullName }
    if ($macPals.Count -lt 10) {
        throw "FAIL [phase38_macos_arm64_x64]: expected 10 *_macos.sb PAL files, found $($macPals.Count)"
    }
    $fout = (& $sbc fmt --check @macPals 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0) {
        throw "FAIL [phase38_macos_arm64_x64]: sbc fmt --check *_macos.sb failed:`n$fout"
    }

    # 3. Emit macos-arm64 LLVM IR for flagship multithreaded HTTP server examples/sbhttpd.sb
    $httpdPath = Join-Path $root "examples\sbhttpd.sb"
    $httpdLl   = Join-Path $tmp "phase38_sbhttpd_macos_arm64.ll"
    $comp1 = (& $sbc build $httpdPath --target macos-arm64 --emit-llvm -o $httpdLl 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or !(Test-Path $httpdLl)) {
        throw "FAIL [phase38_macos_arm64_x64]: macos-arm64 IR emission for sbhttpd failed:`n$comp1"
    }
    $ll1 = Get-Content -Path $httpdLl -Raw
    if ($ll1 -notmatch 'target triple = "arm64-apple-darwin"' -or
        $ll1 -notmatch 'target datalayout = "e-m:o-' -or
        $ll1 -notmatch '/usr/lib/libSystem\.B\.dylib' -or
        $ll1 -notmatch 'pthread_create' -or
        $ll1 -notmatch '_NSGetArgc') {
        throw "FAIL [phase38_macos_arm64_x64]: sbhttpd macos-arm64 IR missing Darwin arm64 / libSystem symbols"
    }
    if ($ll1 -match 'kernel32\.dll|ws2_32\.dll|libc\.so\.6|libm\.so\.6|__errno_location') {
        throw "FAIL [phase38_macos_arm64_x64]: sbhttpd macos-arm64 IR leaked Windows or Linux symbols"
    }

    # 4. Emit macos-x64 LLVM IR for examples/sbwc.sb
    $sbwcPath = Join-Path $root "examples\sbwc.sb"
    $sbwcLl   = Join-Path $tmp "phase38_sbwc_macos_x64.ll"
    $comp2 = (& $sbc build $sbwcPath --target macos-x64 --emit-llvm -o $sbwcLl 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or !(Test-Path $sbwcLl)) {
        throw "FAIL [phase38_macos_arm64_x64]: macos-x64 IR emission for sbwc failed:`n$comp2"
    }
    $ll2 = Get-Content -Path $sbwcLl -Raw
    if ($ll2 -notmatch 'target triple = "x86_64-apple-darwin"' -or $ll2 -notmatch '/usr/lib/libSystem\.B\.dylib') {
        throw "FAIL [phase38_macos_arm64_x64]: sbwc macos-x64 IR missing Darwin x86_64 triple/libSystem"
    }

    # 5. Cross-compile BOTH arm64-apple-darwin and x86_64-apple-darwin IR to real Mach-O 64-bit object files with Clang
    $clangExe = $null
    if (Test-Path "C:\Program Files\LLVM\bin\clang.exe") {
        $clangExe = "C:\Program Files\LLVM\bin\clang.exe"
    } else {
        $cmd = Get-Command clang -ErrorAction SilentlyContinue
        if ($cmd) { $clangExe = $cmd.Source }
    }
    if ($clangExe) {
        $armObj = Join-Path $tmp "phase38_sbhttpd_arm64.o"
        $clArm = (& $clangExe -O3 -c --target=arm64-apple-darwin $httpdLl -o $armObj 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0 -or !(Test-Path $armObj)) {
            throw "FAIL [phase38_macos_arm64_x64]: clang arm64-apple-darwin cross-compile failed:`n$clArm"
        }
        $ah = [System.IO.File]::ReadAllBytes($armObj)
        if ($ah.Length -lt 4 -or $ah[0] -ne 0xCF -or $ah[1] -ne 0xFA -or $ah[2] -ne 0xED -or $ah[3] -ne 0xFE) {
            throw "FAIL [phase38_macos_arm64_x64]: arm64 output missing Mach-O 64-bit magic (CF FA ED FE)"
        }

        $x64Obj = Join-Path $tmp "phase38_sbwc_x64.o"
        $clX64 = (& $clangExe -O3 -c --target=x86_64-apple-darwin $sbwcLl -o $x64Obj 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0 -or !(Test-Path $x64Obj)) {
            throw "FAIL [phase38_macos_arm64_x64]: clang x86_64-apple-darwin cross-compile failed:`n$clX64"
        }
        $xh = [System.IO.File]::ReadAllBytes($x64Obj)
        if ($xh.Length -lt 4 -or $xh[0] -ne 0xCF -or $xh[1] -ne 0xFA -or $xh[2] -ne 0xED -or $xh[3] -ne 0xFE) {
            throw "FAIL [phase38_macos_arm64_x64]: x86_64 output missing Mach-O 64-bit magic (CF FA ED FE)"
        }
    }

    $script:PassedCount++
    Write-Host "PASS [macos-25/25]   phase38_macos_arm64_x64"
}

# 47. Phase 39: Self-Hosting Stage 1 — Antimony Lexer & Canonical Formatter (compiler/)
if (Should-RunTest "phase39_self_hosted_sbfmt") {
    $compDir = Join-Path $root "compiler"
    $sbfmtExe = Join-Path $tmp "phase39_sbfmt.exe"

    Push-Location $compDir
    try {
        # 1. Verify compiler/ sources pass canonical formatting
        $fchk = (& $sbc fmt --check 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0) {
            throw "FAIL [phase39_self_hosted_sbfmt]: sbc fmt --check in compiler/ failed:`n$fchk"
        }

        # 2. Run self-hosted unit tests (native x64 + LLVM -O3 when available)
        $tNative = (& $sbc test 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0) {
            throw "FAIL [phase39_self_hosted_sbfmt]: sbc test in compiler/ failed:`n$tNative"
        }
        if (-not $Quick -and $hasClang) {
            $tLlvm = (& $sbc test --llvm 2>&1) -join "`n"
            if ($LASTEXITCODE -ne 0) {
                throw "FAIL [phase39_self_hosted_sbfmt]: sbc test --llvm in compiler/ failed:`n$tLlvm"
            }
        }

        # 3. Verify compiler/ type-checks cleanly for Linux x64 and macOS arm64
        $cLin = (& $sbc check --target linux-x64 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0) {
            throw "FAIL [phase39_self_hosted_sbfmt]: sbc check --target linux-x64 failed:`n$cLin"
        }
        $cMac = (& $sbc check --target macos-arm64 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0) {
            throw "FAIL [phase39_self_hosted_sbfmt]: sbc check --target macos-arm64 failed:`n$cMac"
        }

        # 4. Build standalone self-hosted sbfmt executable
        $bOut = (& $sbc build -o $sbfmtExe 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0 -or !(Test-Path $sbfmtExe)) {
            throw "FAIL [phase39_self_hosted_sbfmt]: sbc build in compiler/ failed:`n$bOut"
        }
    } finally {
        Pop-Location
    }

    # 5. Run self-hosted sbfmt --selftest and --check on compiler/src/*.sb
    $st = (& $sbfmtExe --selftest 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or $st -notmatch "sbfmt selftest ok") {
        throw "FAIL [phase39_self_hosted_sbfmt]: sbfmt --selftest failed:`n$st"
    }
    $compSrcs = Get-ChildItem -Path (Join-Path $compDir "src") -Filter "*.sb" | ForEach-Object { $_.FullName }
    $sc = (& $sbfmtExe --check @compSrcs 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0) {
        throw "FAIL [phase39_self_hosted_sbfmt]: sbfmt --check on compiler/src/*.sb failed:`n$sc"
    }

    # 6. Raw byte-for-byte parity check: self-hosted sbfmt vs C sbc fmt
    $diffFiles = @(
        (Join-Path $root "std\vec.sb"),
        (Join-Path $root "std\json.sb"),
        (Join-Path $root "std\http.sb"),
        (Join-Path $root "std\thread.sb"),
        (Join-Path $compDir "src\lexer.sb"),
        (Join-Path $compDir "src\fmt.sb")
    )
    $outC  = Join-Path $tmp "phase39_c.out"
    $outSb = Join-Path $tmp "phase39_sb.out"
    foreach ($df in $diffFiles) {
        cmd /c "`"$sbc`" fmt `"$df`" > `"$outC`""
        $eC = $LASTEXITCODE
        cmd /c "`"$sbfmtExe`" `"$df`" > `"$outSb`""
        $eSb = $LASTEXITCODE
        if ($eC -ne 0 -or $eSb -ne 0) {
            throw "FAIL [phase39_self_hosted_sbfmt]: formatter exit mismatch on $df (c=$eC sb=$eSb)"
        }
        $bC  = [System.IO.File]::ReadAllBytes($outC)
        $bSb = [System.IO.File]::ReadAllBytes($outSb)
        if ($bC.Length -ne $bSb.Length) {
            throw "FAIL [phase39_self_hosted_sbfmt]: byte length mismatch on $df (c=$($bC.Length) sb=$($bSb.Length))"
        }
        for ($bi = 0; $bi -lt $bC.Length; $bi++) {
            if ($bC[$bi] -ne $bSb[$bi]) {
                throw "FAIL [phase39_self_hosted_sbfmt]: byte $bi differs on $df (c=$($bC[$bi]) sb=$($bSb[$bi]))"
            }
        }
    }

    # 7. Verify -w in-place formatting + --check round-trip
    $messy = Join-Path $tmp "phase39_messy.sb"
    [System.IO.File]::WriteAllText($messy, "fn   add(a:i64,b:i64):i64{`nreturn a+b`n}`n")
    $chkBefore = (& $sbfmtExe --check $messy 2>&1) -join "`n"
    if ($LASTEXITCODE -eq 0) {
        throw "FAIL [phase39_self_hosted_sbfmt]: sbfmt --check should fail on unformatted file"
    }
    $wOut = (& $sbfmtExe -w $messy 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0) {
        throw "FAIL [phase39_self_hosted_sbfmt]: sbfmt -w failed:`n$wOut"
    }
    $chkAfter = (& $sbfmtExe --check $messy 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0) {
        throw "FAIL [phase39_self_hosted_sbfmt]: sbfmt --check after -w failed:`n$chkAfter"
    }

    $script:PassedCount++
    Write-Host "PASS [self-host]     phase39_self_hosted_sbfmt"
}

# 48. Phase 40: LLVM Backend Optimization Pass (Direct Intrinsics, Switch Dispatch, Large-Agg sret/noalias, noundef/range, --cpu)
if (Should-RunTest "phase40_llvm_optimizations" $true) {
    $p40Src = Join-Path $tmp "phase40_opt.sb"
    $p40Ll  = Join-Path $tmp "phase40_opt.ll"
    $p40Exe = Join-Path $tmp "phase40_opt_generic.exe"
    $p40Code = @'
import "std/math.sb"
import "std/mem.sb"

struct BigVec4 {
    x: i64
    y: i64
    z: i64
    w: i64
}

enum BigResult {
    Ok(BigVec4)
    Err(i64)
}

enum Op {
    Add
    Sub
    Mul
    Xor
}

fn apply_op(v: BigVec4, op: Op): BigVec4 {
    match op {
        .Add { return BigVec4 { x: v.x + 1, y: v.y + 2, z: v.z + 3, w: v.w + 4 } }
        .Sub { return BigVec4 { x: v.x - 1, y: v.y - 2, z: v.z - 3, w: v.w - 4 } }
        .Mul { return BigVec4 { x: v.x * 2, y: v.y * 2, z: v.z * 2, w: v.w * 2 } }
        .Xor { return BigVec4 { x: v.x ^ 7, y: v.y ^ 7, z: v.z ^ 7, w: v.w ^ 7 } }
    }
}

fn try_big(v: BigVec4, fail: bool): BigResult {
    if fail {
        return .Err(99)
    }
    return .Ok(apply_op(v, Op.Add))
}

fn chain_big(v: BigVec4, fail: bool): BigResult {
    var inner = try_big(v, fail)?
    return .Ok(apply_op(inner, Op.Mul))
}

fn main() {
    // 1. Direct + indirect function-pointer calls with large >16B sret/noalias aggregates
    var v0 = BigVec4 { x: 10, y: 20, z: 30, w: 40 }
    var fp: fn(BigVec4, Op): BigVec4 = apply_op
    var v1 = fp(v0, Op.Add)
    var v2 = apply_op(v1, Op.Sub)
    if v2.x != 10 || v2.y != 20 || v2.z != 30 || v2.w != 40 {
        print("FAIL big direct/indirect")
        exit(1)
    }

    // 2. Large tagged-union return + `?` error propagation with sret
    var r_ok = chain_big(v0, false)
    match r_ok {
        .Ok(b) {
            if b.x != 22 || b.y != 44 || b.z != 66 || b.w != 88 {
                print("FAIL chain_big ok")
                exit(2)
            }
        }
        .Err(_) {
            print("FAIL chain_big unexpected err")
            exit(3)
        }
    }
    var r_err = chain_big(v0, true)
    match r_err {
        .Ok(_) {
            print("FAIL chain_big expected err")
            exit(4)
        }
        .Err(code) {
            if code != 99 {
                print("FAIL chain_big err code")
                exit(5)
            }
        }
    }

    // 3. Direct LLVM math & memory intrinsics (sqrt, fabs, floor, ceil, copysign, copy_mem, eq_mem)
    var xs: [4]f64 = [4.0, 9.0, 16.0, 25.0]
    var sum = 0.0
    loop x in xs {
        sum += sqrt(fabs(-x)) + floor(x + 0.7) + ceil(x - 0.3)
    }
    if i64(sum) != 122 {
        print("FAIL math intrinsics: {}", i64(sum))
        exit(6)
    }
    var neg_one = copysign(1.0, -5.0)
    if neg_one > -0.99 || neg_one < -1.01 {
        print("FAIL copysign")
        exit(7)
    }

    var buf1: [8]u8 = [1, 2, 3, 4, 5, 6, 7, 8]
    var buf2: [8]u8 = [0, 0, 0, 0, 0, 0, 0, 0]
    copy_mem(&buf2[0], &buf1[0], 8)
    if !eq_mem(&buf1[0], &buf2[0], 8) {
        print("FAIL mem intrinsics")
        exit(8)
    }
    print("phase40_ok")
}
'@
    [System.IO.File]::WriteAllText($p40Src, $p40Code)

    # 1. Emit release LLVM IR and verify Phase 40 IR optimizations are present
    $irOut = (& $sbc build $p40Src --release --emit-llvm -o $p40Ll 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or !(Test-Path $p40Ll)) {
        throw "FAIL [phase40_llvm_optimizations]: --emit-llvm failed:`n$irOut"
    }
    $ll = Get-Content -Path $p40Ll -Raw
    if ($ll -notmatch 'call double @llvm\.sqrt\.f64' -or
        $ll -notmatch 'call double @llvm\.fabs\.f64' -or
        $ll -notmatch 'call double @llvm\.floor\.f64' -or
        $ll -notmatch 'call double @llvm\.ceil\.f64' -or
        $ll -notmatch 'call double @llvm\.copysign\.f64') {
        throw "FAIL [phase40_llvm_optimizations]: emitted IR missing direct LLVM math intrinsics"
    }
    if ($ll -notmatch 'sret\(%sb\.st\.BigVec4\)' -or
        $ll -notmatch 'sret\(%sb\.en\.BigResult\)' -or
        $ll -notmatch 'ptr noalias noundef align 8') {
        throw "FAIL [phase40_llvm_optimizations]: emitted IR missing large-aggregate sret/noalias ABI"
    }
    if ($ll -notmatch 'switch i32 ' -or
        $ll -notmatch 'add nuw nsw i64' -or
        $ll -notmatch '!range !0' -or
        $ll -notmatch 'define internal nonnull noundef ptr @sb_chk_null') {
        throw "FAIL [phase40_llvm_optimizations]: emitted IR missing switch / nuw nsw / !range / nonnull noundef"
    }
    if ($ll -match '@sb_ext_sqrt\b|@sb_ext_memcpy\b|@sb_ext_memcmp\b') {
        throw "FAIL [phase40_llvm_optimizations]: intrinsified externs should not emit indirect @sb_ext_* globals"
    }

    # 2. Verify `--llvm --cpu generic` portable release build executes cleanly
    $bGen = (& $sbc build $p40Src --llvm --cpu generic -o $p40Exe 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or !(Test-Path $p40Exe)) {
        throw "FAIL [phase40_llvm_optimizations]: --llvm --cpu generic build failed:`n$bGen"
    }
    $rGen = (& $p40Exe 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or $rGen.Trim() -ne "phase40_ok") {
        throw "FAIL [phase40_llvm_optimizations]: --cpu generic run failed (exit=$LASTEXITCODE):`n$rGen"
    }

    # 3. Verify `--llvm --cpu native` run executes cleanly
    $rNat = (& $sbc run $p40Src --llvm --cpu native 2>&1) -join "`n"
    if ($LASTEXITCODE -ne 0 -or $rNat -notmatch "phase40_ok") {
        throw "FAIL [phase40_llvm_optimizations]: --llvm --cpu native run failed:`n$rNat"
    }

    $script:PassedCount++
    Write-Host "PASS [llvm-opt]      phase40_llvm_optimizations"
}

if ($script:SkippedCount -gt 0) {
    Write-Host "`nAll $($script:PassedCount) selected tests passed ($($script:SkippedCount) skipped)."
} else {
    Write-Host "`nAll $($script:PassedCount) tests passed."
}
