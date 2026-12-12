// Calc - light-weight calculator, 240x240 round screen
// Layout: system header(y0-24) | page indicator + NEXT + SYM(y32)
//   | expr(y52) | result(y70) | five 4x4 key pages y100-208
// NUM : digits/decimal/00/+/-/C/DEL/=
// SYM1: + - * / % ^ LOG LN ABS ROUND SIGN 1/x
// SYM2: roots/trig/inverse trig/hyperbolic
// SYM3: factorial/combinatorics/min/max/clamp/GCD/LCM/sum/product/exp
// SYM4: comparison/logic/bitwise
// SYM toggles NUM <-> last symbol page; NEXT cycles the four symbol pages.
// Math: no eval; small state machine (acc/op/cur). Trig in DEGREES.
// ANSI caps only - safe for built-in fonts.
// EVENT_CLICKED broken in this fork -> use EVENT_PRESSED (same as timer).

var activity = cos.activity.current();
var view = cos.activity.getView(activity);
cos.activity.setTitle(activity, "Calc");

var BG = 0x0E0E14;
var WHITE = 0xFFFFFF;
var GREY = 0x8A8F98;
var ACCENT = 0x4A90D9;
var KEY_OPA = 16;          // key idle bg
var KEY_OPA_PRESS = 46;    // pressed highlight
var MODE_OPA = 26;         // SYM button idle
var MODE_OPA_ACTIVE = 82;  // SYM page active

function hex(v) { return lv.color.hex(v); }

var R = {};
R.root = new lv.obj(view);
R.root.setSize(240, 240);
R.root.setPos(0, 0);
R.root.setStyleRadius(0, 0);
R.root.setStyleBgOpa(255, 0);
R.root.setStyleBgColor(hex(BG), 0);
R.root.setStylePadAll(0, 0);
R.root.setStyleBorderWidth(0, 0);
R.root.removeFlag(lv.OBJ_FLAG_SCROLLABLE);
R.root.setScrollbarMode(0);

// ===================== display area =====================
var pageLbl = new lv.label(R.root);
pageLbl.setSize(60, 20);
pageLbl.setPos(24, 32);
pageLbl.setStyleTextAlign(lv.TEXT_ALIGN_CENTER, 0);
pageLbl.setFontSize(12);
pageLbl.setStyleTextColor(GREY, 0);
pageLbl.setStyleTextOpa(170, 0);
pageLbl.setText("NUM");
pageLbl.removeFlag(lv.OBJ_FLAG_SCROLLABLE);

var nextBtn = new lv.button(R.root);
nextBtn.setSize(40, 20);
nextBtn.setPos(94, 32);
nextBtn.setStyleRadius(999, 0);
nextBtn.setStyleBgOpa(MODE_OPA, 0);
nextBtn.setStyleBgColor(hex(ACCENT), 0);
nextBtn.setStylePadAll(0, 0);
nextBtn.setStyleBorderWidth(0, 0);
nextBtn.setExtClickArea(4);
var nextLbl = new lv.label(nextBtn);
nextLbl.setSize(40, 20);
nextLbl.setStyleTextAlign(lv.TEXT_ALIGN_CENTER, 0);
nextLbl.setFontSize(12);
nextLbl.setStyleTextColor(WHITE, 0);
nextLbl.setStyleTextOpa(240, 0);
nextLbl.setText("NEXT");
nextLbl.align(lv.ALIGN_CENTER, 0, 0);
nextLbl.removeFlag(lv.OBJ_FLAG_SCROLLABLE);
nextLbl.removeFlag(lv.OBJ_FLAG_CLICKABLE);
nextBtn.addFlag(lv.OBJ_FLAG_HIDDEN);

var symBtn = new lv.button(R.root);
symBtn.setSize(60, 20);
symBtn.setPos(140, 32);
symBtn.setStyleRadius(999, 0);
symBtn.setStyleBgOpa(MODE_OPA, 0);
symBtn.setStyleBgColor(hex(ACCENT), 0);
symBtn.setStylePadAll(0, 0);
symBtn.setStyleBorderWidth(0, 0);
symBtn.setExtClickArea(6);
var symLbl = new lv.label(symBtn);
symLbl.setSize(60, 20);
symLbl.setStyleTextAlign(lv.TEXT_ALIGN_CENTER, 0);
symLbl.setFontSize(12);
symLbl.setStyleTextColor(WHITE, 0);
symLbl.setStyleTextOpa(240, 0);
symLbl.setText("SYM");
symLbl.align(lv.ALIGN_CENTER, 0, 0);
symLbl.removeFlag(lv.OBJ_FLAG_SCROLLABLE);
symLbl.removeFlag(lv.OBJ_FLAG_CLICKABLE);

var exprLabel = new lv.label(R.root);
exprLabel.setSize(192, 16);   // 右缘 216 ≤ 圆 y52 处右界 219（透明背景，右对齐）
exprLabel.setPos(24, 52);
exprLabel.setFontSize(12);   // 12px 请求落 jbm_13（系统新小字号档）
exprLabel.setStyleTextColor(GREY, 0);
exprLabel.setStyleTextOpa(170, 0);
exprLabel.setStyleTextAlign(lv.TEXT_ALIGN_RIGHT, 0);
exprLabel.removeFlag(lv.OBJ_FLAG_CLICKABLE);
exprLabel.removeFlag(lv.OBJ_FLAG_SCROLLABLE);

var resLabel = new lv.label(R.root);
resLabel.setSize(196, 30);   // 右缘 218 ≤ 圆 y70 处右界 229
resLabel.setPos(22, 70);
resLabel.setFontSize(18);
resLabel.setStyleTextColor(WHITE, 0);
resLabel.setStyleTextOpa(250, 0);
resLabel.setStyleTextAlign(lv.TEXT_ALIGN_RIGHT, 0);
resLabel.removeFlag(lv.OBJ_FLAG_CLICKABLE);
resLabel.removeFlag(lv.OBJ_FLAG_SCROLLABLE);

// ===================== key pages =====================
var COLS = 4, ROWS = 4;
var COL_W = 35, COL_GAP = 4, ROW_H = 24, ROW_GAP = 4;
var GRID_X = 43, GRID_Y = 100;

var NUM_KEYS = [["7", "8", "9", "C"],
                ["4", "5", "6", "DEL"],
                ["1", "2", "3", "+/-"],
                ["0", ".", "00", "="]];

var SYM_KEYS = [
    // 1: basic arithmetic, powers/logs and numeric transforms
    [["+", "-", "*", "/"],
     ["%", "^", "LOG", "LN"],
     ["ABS", "ROUND", "SIGN", "1/x"],
     ["C", "DEL", "=", "PI"]],
    // 2: roots, trig (inverse included) and hyperbolic
    [["SQRT", "CBRT", "SIN", "COS"],
     ["TAN", "ASIN", "ACOS", "ATAN"],
     ["SINH", "COSH", "TANH", "ASINH"],
     ["ACOSH", "ATANH", "C", "="]],
    // 3: factorial/combinatorics, aggregates, exp/logs and constants
    [["N!", "NCR", "NPR", "MIN"],
     ["MAX", "CLMP", "GCD", "LCM"],
     ["SUM", "PROD", "EXP", "LOG2"],
     ["DEL", "C", "=", "E"]],
    // 4: comparison, boolean logic and bitwise/shift
    [[">", "<", ">=", "<="],
     ["==", "!=", "LAND", "LOR"],
     ["LNOT", "AND", "OR", "XOR"],
     ["NOT", "SHL", "SHR", "="]]
];

function makePage() {
    var p = new lv.obj(R.root);
    p.setSize(COLS * COL_W + (COLS - 1) * COL_GAP,
              ROWS * ROW_H + (ROWS - 1) * ROW_GAP);
    p.setPos(GRID_X, GRID_Y);
    p.setStyleRadius(0, 0);
    p.setStyleBgOpa(0, 0);
    p.setStylePadAll(0, 0);
    p.setStyleBorderWidth(0, 0);
    p.removeFlag(lv.OBJ_FLAG_CLICKABLE);
    p.removeFlag(lv.OBJ_FLAG_SCROLLABLE);
    p.setScrollbarMode(0);
    return p;
}

var numPage = makePage();
var symPages = [];
for (var p = 0; p < SYM_KEYS.length; p++) symPages.push(makePage());

function makeKey(parent, r, c, cap) {
    var b = new lv.button(parent);
    b.setSize(COL_W, ROW_H);
    b.setPos(c * (COL_W + COL_GAP), r * (ROW_H + ROW_GAP));
    b.setStyleRadius(999, 0);
    b.setStyleBgOpa(KEY_OPA, 0);
    b.setStyleBgColor(hex(WHITE), 0);
    b.setStylePadAll(0, 0);
    b.setStyleBorderWidth(0, 0);
    b.setExtClickArea(3);
    var l = new lv.label(b);
    l.setSize(COL_W, ROW_H);
    l.setStyleTextAlign(lv.TEXT_ALIGN_CENTER, 0);
    l.setFontSize(10);
    l.setStyleTextColor(WHITE, 0);
    l.setStyleTextOpa(230, 0);
    l.setText(cap);
    l.align(lv.ALIGN_CENTER, 0, 0);
    l.removeFlag(lv.OBJ_FLAG_SCROLLABLE);
    l.removeFlag(lv.OBJ_FLAG_CLICKABLE);
    b.addEventCb(function () {
        b.setStyleBgOpa(KEY_OPA_PRESS, 0);
        dispatch(cap);
    }, lv.EVENT_PRESSED, null);
    b.addEventCb(function () {
        b.setStyleBgOpa(KEY_OPA, 0);
    }, lv.EVENT_RELEASED, null);
}

for (var r = 0; r < ROWS; r++) {
    for (var c = 0; c < COLS; c++) {
        makeKey(numPage, r, c, NUM_KEYS[r][c]);
    }
}
for (var p = 0; p < SYM_KEYS.length; p++) {
    for (var r = 0; r < ROWS; r++) {
        for (var c = 0; c < COLS; c++) {
            makeKey(symPages[p], r, c, SYM_KEYS[p][r][c]);
        }
    }
}

// ===================== math state machine =====================
var acc = null;        // stored operand (null = none)
var op = null;         // pending binary op
var cur = "0";         // current entry (string)
var fresh = true;      // true: next digit starts a new operand
var over = false;      // error state

function num(s) { return parseFloat(s); }

function fmtNum(x) {
    if (typeof x !== "number" || isNaN(x) || !isFinite(x)) return "Error";
    var s = parseFloat(x.toPrecision(12)).toString();
    if (s.length > 14) s = x.toExponential(6);
    return s;
}

function isInt(x) { return isFinite(x) && Math.floor(x) === x; }
function asInt(x) { return x | 0; }

function fact(n) {
    if (!isInt(n) || n < 0 || n > 170) return NaN;
    var r = 1;
    for (var i = 2; i <= n; i++) r *= i;
    return r;
}

function gcd(a, b) {
    a = Math.abs(asInt(a)); b = Math.abs(asInt(b));
    while (b !== 0) { var t = a % b; a = b; b = t; }
    return a;
}

function logBase(x, b) { return Math.log(x) / Math.log(b); }
function cbrt(x) { return x < 0 ? -Math.pow(-x, 1 / 3) : Math.pow(x, 1 / 3); }
function rad2deg(x) { return x * 180 / Math.PI; }

function sinh(x) { return (Math.exp(x) - Math.exp(-x)) / 2; }
function cosh(x) { return (Math.exp(x) + Math.exp(-x)) / 2; }
function tanh(x) {
    if (x > 20) return 1;
    if (x < -20) return -1;
    var e = Math.exp(2 * x);
    return (e - 1) / (e + 1);
}
function asinh(x) { return Math.log(x + Math.sqrt(x * x + 1)); }
function acosh(x) { return x < 1 ? NaN : Math.log(x + Math.sqrt(x * x - 1)); }
function atanh(x) { return Math.abs(x) >= 1 ? NaN : 0.5 * Math.log((1 + x) / (1 - x)); }

function evalOp(a, b, o) {
    switch (o) {
        case "add": return a + b;
        case "sub": return a - b;
        case "mul": return a * b;
        case "div": return b === 0 ? NaN : a / b;
        case "pow": return Math.pow(a, b);
        case "mod": return b === 0 ? NaN : a % b;
        case "ncr": {
            var fn = fact(a), fk = fact(b), fnk = fact(a - b);
            if (isNaN(fn) || isNaN(fk) || isNaN(fnk) || a < b) return NaN;
            return fn / (fk * fnk);
        }
        case "npr": {
            var fp = fact(a), fpn = fact(a - b);
            if (isNaN(fp) || isNaN(fpn) || a < b) return NaN;
            return fp / fpn;
        }
        case "min": return Math.min(a, b);
        case "max": return Math.max(a, b);
        case "clmp": return b < 0 ? NaN : (a < 0 ? 0 : (a > b ? b : a));
        case "gcd": return gcd(a, b);
        case "lcm": {
            var g = gcd(a, b);
            return g === 0 ? 0 : Math.abs(asInt(a) * asInt(b)) / g;
        }
        case "gt": return a > b ? 1 : 0;
        case "lt": return a < b ? 1 : 0;
        case "ge": return a >= b ? 1 : 0;
        case "le": return a <= b ? 1 : 0;
        case "eq": return a === b ? 1 : 0;
        case "ne": return a !== b ? 1 : 0;
        case "land": return (a !== 0 && b !== 0) ? 1 : 0;
        case "lor": return (a !== 0 || b !== 0) ? 1 : 0;
        case "band": return asInt(a) & asInt(b);
        case "bor": return asInt(a) | asInt(b);
        case "bxor": return asInt(a) ^ asInt(b);
        case "shl": return asInt(a) << asInt(b);
        case "shr": return asInt(a) >> asInt(b);
    }
    return b;
}

function opSym(o) {
    switch (o) {
        case "add": return "+";
        case "sub": return "-";
        case "mul": return "*";
        case "div": return "/";
        case "pow": return "^";
        case "mod": return "%";
        case "ncr": return "NCR";
        case "npr": return "NPR";
        case "min": return "MIN";
        case "max": return "MAX";
        case "clmp": return "CLMP";
        case "gcd": return "GCD";
        case "lcm": return "LCM";
        case "gt": return ">";
        case "lt": return "<";
        case "ge": return ">=";
        case "le": return "<=";
        case "eq": return "==";
        case "ne": return "!=";
        case "land": return "LAND";
        case "lor": return "LOR";
        case "band": return "AND";
        case "bor": return "OR";
        case "bxor": return "XOR";
        case "shl": return "SHL";
        case "shr": return "SHR";
    }
    return "";
}

function err() {
    over = true;
    cur = "Error";
    render();
}

function digit(d) {
    if (over) { clearAll(); }
    if (fresh) {
        cur = (d === ".") ? "0." : d;
        fresh = false;
    } else if (d === ".") {
        if (cur.indexOf(".") < 0) cur += ".";
    } else {
        if (cur === "0") cur = d;
        else if (cur === "-0") cur = "-" + d;
        else cur += d;
    }
    render();
}

function zeros() {
    if (over) clearAll();
    if (cur === "0" || cur === "-0") return;
    if (fresh) { cur = "0"; fresh = false; }
    else cur += "00";
    render();
}

function negate() {
    if (over) clearAll();
    if (cur === "0" || cur === "-0") return;
    cur = cur.charAt(0) === "-" ? cur.substring(1) : "-" + cur;
    fresh = false;
    render();
}

function constant(x) {
    if (over) clearAll();
    cur = fmtNum(x);
    fresh = true;
    render();
}

function binop(o) {
    if (over) return;
    if (op !== null && !fresh) {                 // chain: settle previous first
        var r = evalOp(num(acc), num(cur), op);
        if (isNaN(r) || !isFinite(r)) return err();
        cur = fmtNum(r);
        acc = cur;
    } else if (op === null) {
        acc = cur;
    }
    op = o;
    fresh = true;
    render();
}

function equals() {
    if (over || op === null) return;
    var r = evalOp(num(acc), num(cur), op);
    if (isNaN(r) || !isFinite(r)) return err();
    acc = null;
    op = null;
    cur = fmtNum(r);
    fresh = true;
    render();
}

function unary(f) {
    if (over) return;
    var r = f(num(cur));
    if (isNaN(r) || !isFinite(r)) return err();
    cur = fmtNum(r);
    fresh = true;
    render();
}

function clearAll() {
    acc = null; op = null; cur = "0"; fresh = true; over = false;
    render();
}

function back() {
    if (over) { clearAll(); return; }
    if (fresh) return;                           // settled result: no backspace
    cur = cur.length > 1 ? cur.slice(0, -1) : "0";
    if (cur === "-") cur = "0";
    render();
}

function deg(f) {                                // trig in degrees
    return function (x) { return f(x * Math.PI / 180); };
}

function dispatch(cap) {
    if (!cap) return;
    switch (cap) {
        case "0": case "1": case "2": case "3": case "4":
        case "5": case "6": case "7": case "8": case "9":
            digit(cap); break;
        case ".": digit("."); break;
        case "00": zeros(); break;
        case "+/-": negate(); break;
        case "1/x": unary(function (x) { return 1 / x; }); break;
        case "PI": constant(Math.PI); break;
        case "E": constant(Math.E); break;
        case "+": binop("add"); break;
        case "-": binop("sub"); break;
        case "*": binop("mul"); break;
        case "/": binop("div"); break;
        case "%": binop("mod"); break;
        case "^": binop("pow"); break;
        case "NCR": binop("ncr"); break;
        case "NPR": binop("npr"); break;
        case "MIN": binop("min"); break;
        case "MAX": binop("max"); break;
        case "CLMP": binop("clmp"); break;
        case "GCD": binop("gcd"); break;
        case "LCM": binop("lcm"); break;
        case ">": binop("gt"); break;
        case "<": binop("lt"); break;
        case ">=": binop("ge"); break;
        case "<=": binop("le"); break;
        case "==": binop("eq"); break;
        case "!=": binop("ne"); break;
        case "LAND": binop("land"); break;
        case "LOR": binop("lor"); break;
        case "AND": binop("band"); break;
        case "OR": binop("bor"); break;
        case "XOR": binop("bxor"); break;
        case "SHL": binop("shl"); break;
        case "SHR": binop("shr"); break;
        case "=": equals(); break;
        case "C": clearAll(); break;
        case "DEL": back(); break;
        case "LOG": unary(function (x) { return x > 0 ? logBase(x, 10) : NaN; }); break;
        case "LN": unary(function (x) { return x > 0 ? Math.log(x) : NaN; }); break;
        case "LOG2": unary(function (x) { return x > 0 ? logBase(x, 2) : NaN; }); break;
        case "EXP": unary(Math.exp); break;
        case "ABS": unary(Math.abs); break;
        case "ROUND": unary(Math.round); break;
        case "SIGN": unary(function (x) { return x > 0 ? 1 : (x < 0 ? -1 : 0); }); break;
        case "SQRT": unary(function (x) { return x < 0 ? NaN : Math.sqrt(x); }); break;
        case "CBRT": unary(cbrt); break;
        case "SIN": unary(deg(Math.sin)); break;
        case "COS": unary(deg(Math.cos)); break;
        case "TAN": unary(deg(Math.tan)); break;
        case "ASIN": unary(function (x) { return (x < -1 || x > 1) ? NaN : rad2deg(Math.asin(x)); }); break;
        case "ACOS": unary(function (x) { return (x < -1 || x > 1) ? NaN : rad2deg(Math.acos(x)); }); break;
        case "ATAN": unary(function (x) { return rad2deg(Math.atan(x)); }); break;
        case "SINH": unary(sinh); break;
        case "COSH": unary(cosh); break;
        case "TANH": unary(tanh); break;
        case "ASINH": unary(asinh); break;
        case "ACOSH": unary(acosh); break;
        case "ATANH": unary(atanh); break;
        case "N!": unary(fact); break;
        case "SUM": unary(function (x) { return (!isInt(x) || x < 0 || x > 1000000) ? NaN : x * (x + 1) / 2; }); break;
        case "PROD": unary(fact); break;
        case "LNOT": unary(function (x) { return x === 0 ? 1 : 0; }); break;
        case "NOT": unary(function (x) { return ~asInt(x); }); break;
    }
}

// ===================== render / page =====================
function render() {
    resLabel.setText(cur);
    var expr = "";
    if (acc !== null) {
        expr = acc;
        if (op) expr += " " + opSym(op);
        if (op && !fresh) expr += " " + cur;
    }
    exprLabel.setText(expr);
    try { resLabel.setFontSize(cur.length > 12 ? 13 : 18); } catch (e) {}
}

var pages = [numPage, symPages[0], symPages[1], symPages[2], symPages[3]];
var pageIndex = 0;
var lastSymPage = 1;

function showPage(idx) {
    pageIndex = idx;
    for (var i = 0; i < pages.length; i++) {
        if (i === idx) pages[i].removeFlag(lv.OBJ_FLAG_HIDDEN);
        else pages[i].addFlag(lv.OBJ_FLAG_HIDDEN);
    }
    if (idx === 0) {
        pageLbl.setText("NUM");
        nextBtn.addFlag(lv.OBJ_FLAG_HIDDEN);
        symBtn.setStyleBgOpa(MODE_OPA, 0);
    } else {
        pageLbl.setText("SYM " + idx + "/4");
        nextBtn.removeFlag(lv.OBJ_FLAG_HIDDEN);
        symBtn.setStyleBgOpa(MODE_OPA_ACTIVE, 0);
    }
}

function toggleSym() {
    if (pageIndex === 0) showPage(lastSymPage);
    else { lastSymPage = pageIndex; showPage(0); }
}

function nextSym() {
    if (pageIndex === 0) return;
    var nxt = pageIndex >= symPages.length ? 1 : pageIndex + 1;
    lastSymPage = nxt;
    showPage(nxt);
}

symBtn.addEventCb(toggleSym, lv.EVENT_PRESSED, null);
nextBtn.addEventCb(nextSym, lv.EVENT_PRESSED, null);

// ===================== boot =====================
showPage(0);
render();
