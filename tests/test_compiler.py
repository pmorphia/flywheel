"""Black-box tests: build and execute native artifacts, with independent expected results."""

import json
import re
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

# Programs print UTF-8. On Windows, text pipes and files otherwise default to the ANSI code page
# (cp1252), so the suite reruns itself in UTF-8 mode.
if os.name == "nt" and not sys.flags.utf8_mode:
    sys.exit(subprocess.call([sys.executable, "-X", "utf8", *sys.argv]))

COMPILER =str(Path(sys.argv.pop(1)).resolve()) if len(sys.argv) > 1 else "flywheel"
# Diagnostics are compared without color, and last-error records (--error) stay out of $HOME.
for _name in ("FORCE_COLOR", "CLICOLOR_FORCE"):
    os.environ.pop(_name, None)
os.environ["XDG_STATE_HOME"] = tempfile.mkdtemp(prefix="flywheel-test-state-")

POSITIVE = {
    "struct_values": (
        """import math
struct Vec2
    double x = 0
    double y = 0
    function length() returns double
        return math.sqrt(this.x * this.x + this.y * this.y)
    end
    function operator +(Vec2 other) returns Vec2
        return Vec2(this.x + other.x, this.y + other.y)
    end
    function operator *(double k) returns Vec2
        return Vec2(this.x * k, this.y * k)
    end
    function operator -() returns Vec2
        return Vec2(-this.x, -this.y)
    end
    static function unit() returns Vec2
        return Vec2(1, 0)
    end
end
struct Box
    Vec2 low
    Vec2 high
    int id = 7
    function width() returns double
        return this.high.x - this.low.x
    end
end
var a = Vec2(3, 4)
var b = a
b.x = 10
print a.x, b.x, a.length(), Vec2().y, Vec2(5).x
print (a + b).x, (a * 2).y, (2 * a).y, (-a).x, Vec2.unit().x
print a == Vec2(3, 4), a != b, a
var box = Box(Vec2(0, 0), Vec2(5, 6))
box.high.x += 1
box.id = 9
print box.width(), box.id, box
function scaled(Vec2 v, double k) returns Vec2
    v.x *= k
    return v
end
print scaled(a, 2).x, a.x""",
        "3 10 5 0 5\n13 8 8 -3 1\ntrue true Vec2(x=3, y=4)\n6 9 Box(low=Vec2(x=0, y=0), high=Vec2(x=6, y=6), id=9)\n6 3\n",
    ),
    "struct_storage": (
        """import json
import testing
struct P
    double x
    double y
end
enum Kind
    A
    B
end
struct Tagged
    P at
    Kind kind
    bool on
    char mark
end
class Body
    P position
    P[] trail = []
    function step()
        this.trail.push(this.position)
        this.position.x += 1
    end
end
P[] points = [P(1, 2), P(3, 4)]
points.push(P(5, 6))
points[0].x = 9
points[1] = P(7, 7)
for i, p in points do
    print i, p.x + p.y
end
print points.index_of(P(7, 7)), points.contains(P(0, 0)), P(5, 6) in points
print points.remove(P(7, 7)), points.pop().y, points.length
points.sort(function(P l, P r) returns bool => l.x < r.x)
map<string, P> named = {"a": P(1, 2)}
named["a"].y = 5
print named["a"], [P(1, 1), 2][0].x
var body = Body(P(0, 0))
body.step()
body.step()
print body.position.x, body.trail.length, body.trail[1].x
var total = P(0, 0)
var add = function(P p)
    total.x += p.x
end
add(P(2, 0))
add(P(3, 0))
var read = function() returns double => total.x
print total.x, read()
P? maybe = null
print maybe == null, maybe otherwise P(8, 8)
maybe = P(1, 2)
if maybe != null do
    print maybe.y
end
print maybe == P(1, 2), maybe is P
match maybe
    case P found do
        print found.x
    case null do
        print "none"
end
var tag = Tagged(P(1, 2), Kind.B, true, 'q')
tag.at.y = 3
print tag, [tag][0] == tag
print json.encode([P(1, 2)]), json.decode<P>(json.parse("{ \\"x\\": 4, \\"y\\": 5 }")).y
int before = testing.live_objects()
if true do
    P[] many = []
    for i in 0..<100 do
        many.push(P(double(i), 0))
    end
end
print testing.live_objects() == before""",
        "0 11\n1 14\n2 11\n1 false true\ntrue 6 1\nP(x=1, y=5) 1\n2 2 1\n5 5\ntrue P(x=8, y=8)\n2\ntrue true\n1\nTagged(at=P(x=1, y=3), kind=B, on=true, mark='q') true\n[{\"x\":1,\"y\":2}] 5\ntrue\n",
    ),
    "number_constants_as_floats": (
        """function area(double w, double h = 2) returns double
    return w * h
end
double x = 1
float small = 3
double below = -4
double[] items = [1, 2.5, 100 + 28]
print x, small, below, items, area(3), area(3, 4)
print x * 2 + 1, 2 * x, x / 4, x > 0, x == 1
var grow = function(double by) returns double => by * 10
print grow(2)""",
        "1 3 -4 [1, 2.5, 128] 6 12\n3 2 0.25 true true\n20\n",
    ),
    "gc_controls": (
        """import gc
import time
class Node
    Node? next = null
end
class Plain
    string name
    double weight = 1
end
function cycles(int n)
    for i in 0..<n do
        var a = Node()
        var b = Node()
        a.next = b
        b.next = a
    end
end
print gc.threshold(), gc.paused()
gc.pause()
gc.pause()
cycles(500)
print gc.paused(), gc.pending() >= 500
int freed = gc.step(0)
print freed > 0 and freed <= 512
while gc.pending() > 0 do
    freed += gc.step(1ms)
end
print freed, gc.pending()
gc.resume()
print gc.paused()
gc.resume()
gc.resume()
print gc.paused(), gc.threshold(300), gc.threshold()
Plain[] plain = []
for i in 0..<400 do
    plain.push(Plain("p"))
end
print gc.pending() < 300
cycles(1000)
print gc.pending() < 700, gc.collect() >= 0""",
        "20000 false\ntrue true\ntrue\n1000 0\ntrue\nfalse 20000 300\ntrue\ntrue true\n",
    ),
    "math_integers": (
        """import math
print math.cbrt(27.0), math.gcd(12, -18), math.lcm(4, -6), math.lcm(0, 3), math.factorial(5)
print math.sign(-3), math.sign(2.5), math.sign(0)""",
        "3 6 12 0 120\n-1 1 0\n",
    ),
    "multiple_inheritance": (
        """class Named
    string name
    function describe() returns string
        return "named " + this.name
    end
end
class Aged
    int age = 0
    function describe() returns string
        return "aged {this.age}"
    end
    function birthday()
        this.age += 1
    end
end
class Person extends Named, Aged
    constructor(string name, int age)
        super.Named.constructor(name)
        this.age = age
    end
    function describe() returns string
        return super.describe() + " / " + super.Aged.describe()
    end
end
function show(Aged a) returns string
    return "{a.age}"
end
var p = Person("Ann", 30)
p.birthday()
print p.describe(), show(p), p is Named, p is Aged""",
        "named Ann / aged 31 31 true true\n",
    ),
    "diamond_mro": (
        """class Base
    int id = 7
    function who() returns string
        return "base"
    end
end
class Left extends Base
    function who() returns string
        return "left>" + super.who()
    end
end
class Right extends Base
    function who() returns string
        return "right"
    end
end
class Both extends Left, Right
end
print Both().who(), Both().id""",
        "left>base 7\n",
    ),
    "statics_and_access": (
        """class Counter
    static int made = 0
    private int secret = 5
    protected int level = 1
    constructor
        Counter.made += 1
    end
    static function create() returns Counter
        var c = Counter()
        c.secret += 1
        return c
    end
    function peek() returns int
        return this.secret
    end
end
class Sub extends Counter
    function bump() returns int
        this.level += 1
        return this.level
    end
end
var c = Counter.create()
print c.peek(), Sub().bump(), Counter.made""",
        "6 2 2\n",
    ),
    "destructors": (
        """class Base
    destructor
        print "base gone"
    end
end
class Res extends Base
    string name
    destructor
        print "closing {this.name}"
    end
end
function use()
    var r = Res("a")
    print "using {r.name}"
end
use()
var keep = Res("b")
print "end"
""",
        "using a\nclosing a\nbase gone\nend\nclosing b\nbase gone\n",
    ),
    "ternary": (
        """int n = 4
print "big" if n > 3 else "small"
string? s = null
var t = s if s != null else "none"
print t, (1 if n % 2 == 0 else 2) * 10, "a" if n > 9 else "b" if n > 2 else "c"
""",
        "big\nnone 10 b\n",
    ),
    "decorators": (
        """function twice(function(int) returns int f) returns function(int) returns int
    return function(int x) => f(f(x))
end
string[] names = []
function register(function() returns Plugin make)
    names.push(make().name)
end
twice function inc(int x) returns int
    return x + 1
end
register class Plugin
    string name = "p"
end
print inc(5), names""",
        '7 ["p"]\n',
    ),
    "spawn": (
        """function work(int k) returns int
    return k * 2
end
var t = spawn work(21)
var u = spawn function() returns string
    return "block"
end
print t.join(), u.join()""",
        "42 block\n",
    ),
    "hello": ('print "Hello, world!"', "Hello, world!\n"),
    "arithmetic": ("int a = 3\nvar b = 4\nprint a + b", "7\n"),
    "calls": (
        """function add(int a, int b) returns int
return a + b
end
var x = add 2, 3
print add(x, 4)""",
        "9\n",
    ),
    "flow": (
        """int x = 0
while (x < 3) do
x += 1
end
if x == 3 do
print "ok"
else if x == 2 do
print "wrong"
end""",
        "ok\n",
    ),
    "classes": (
        """class Person
string name
int age = 0
function birthday() returns void
this.age += 1
end
function greet() returns string
return "Hi {this.name}!"
end
end
var p = Person "danny", 15
p.birthday()
print p.age
print p.greet()""",
        "16\nHi danny!\n",
    ),
    "markup": (
        """import html.*
component Title = <h1 class="title">{attr inner}</h1>
var name = "Flywheel"
var tree = <>
    <Title>Hello, {name}!</Title>
    <p>Fast &amp; readable</p>
</>
print html.render(tree)""",
        '<h1 class="title">Hello, Flywheel!</h1><p>Fast &amp; readable</p>\n',
    ),
    "escaping": (
        """import html.*
var text = "<script>&\\\"'"
var tree = <p title={text}>{text}</p>
print html.render(tree)""",
        '<p title="&lt;script&gt;&amp;&quot;&#39;">&lt;script&gt;&amp;&quot;&#39;</p>\n',
    ),
    "components": (
        """import html.*
class User
string name
end
component Card = <div style={attr style}><p>{attr user.name}</p>{attr inner}</div>
var u = User("Danny")
print html.render(<Card user={u}>ok</Card>)""",
        '<div style=""><p>Danny</p>ok</div>\n',
    ),
    "arrays": (
        """int[] values = [1, 2, 3]
values[1] = 5
int sum = 0
for value in values do
sum += value
end
print sum
print 5 in values
print len(values)
string[] empty = []
print len(empty)""",
        "9\ntrue\n3\n0\n",
    ),
    "loop_scopes": (
        """var item = 99
for item in [1, 2, 3, 4] do
if item == 2 do
continue
end
if item == 4 do
break
end
print item
end
print item""",
        "1\n3\n99\n",
    ),
    "recursion": (
        """function fib(int n) returns int
if n < 2 do
return n
else do
return fib(n - 1) + fib(n - 2)
end
end
print fib(10)""",
        "55\n",
    ),
    "inferred_defaults": (
        """function twice(int n, int increment = 2)
return n * increment
end
function main() returns void
print twice(5)
end
main""",
        "10\n",
    ),
    "function_reference": (
        """function answer() returns int
return 42
end
var f = answer
print f()""",
        "42\n",
    ),
    "short_circuit": (
        """function side() returns bool
print "BAD"
return true
end
print false and side()
print true or side()
print not false and true""",
        "false\ntrue\ntrue\n",
    ),
    "numeric_rules": (
        """i16 small = 2
float f = small
double d = f
print d
print 7 / 2
print -7 // 2
print -7 % 2
print double(9223372036854775807)
print u8(255)
print i8(-128)""",
        "2\n3.5\n-3\n-1\n9.22337203685478e+18\n255\n-128\n",
    ),
    "strings": (
        'print "{{x}} \\u{1F600} {1 + 2} #"\nprint "a\\nb"',
        "{x} 😀 3 #\na\nb\n",
    ),
    "nullable": (
        'string? s = null\nprint s == null\ns = "ok"\nprint s != null',
        "true\ntrue\n",
    ),
    "ownership": (
        """class User
string name
end
function make() returns User
return User("retained")
end
function identity(User p) returns User
return p
end
var user = identity(make())
print user.name
string[] xs = ["a", "b"]
xs[0] = "c"
print xs[0]""",
        "retained\nc\n",
    ),
    "libraries": (
        """import math
import time
import testing
import fs
fs.write("test.txt", "abc")
print fs.exists("test.txt")
print fs.read("test.txt")
fs.remove("test.txt")
print fs.exists("test.txt")
print math.sqrt(9.0)
testing.assert(time.monotonic() > 0.0, "clock")""",
        "true\nabc\nfalse\n3\n",
    ),
    "semicolon": ("int a = 1; a += 2; print a", "3\n"),
    "boolean_attributes": (
        """import html.*
print html.render(<button disabled={false}>a</button>)
print html.render(<input disabled={true} />)""",
        '<button>a</button>\n<input disabled="">\n',
    ),
}
POSITIVE.update(
    {
        "json": (
            'import json\nvar value = json.parse("{{\\"x\\": 42, \\"yes\\": true, \\"label\\": \\"ok\\"}}")\nprint json.as_int(json.get(value, "x"))\nprint json.as_bool(json.get(value, "yes"))\nprint json.as_string(json.get(value, "label"))\nprint json.has(value, "missing")\nprint json.kind(value)\nprint json.stringify(value)',
            '42\ntrue\nok\nfalse\nobject\n{"label":"ok","x":42,"yes":true}\n',
        ),
        "class_json": (
            'class Person\nstring name\nint age = 15\nend\nvar person = Person.from_json("{{\\"name\\": \\"Danny\\"}}")\nprint person.name\nprint person.age\nvar other = Person.from_json("{{\\"name\\": \\"D\\", \\"age\\": 9223372036854775807}}")\nprint other.age',
            "Danny\n15\n9223372036854775807\n",
        ),
        "markup_comments": (
            'import html.*\nprint <div><!-- note --><p>hi</p></div>\nprint <p>a <!-- {x} </p> --> b</p>\nprint <ul>\n    <!-- multi\n         line -->\n    <li>one</li>\n</ul>\nprint <><!----><i>x</i></>',
            "<div><p>hi</p></div>\n<p>a  b</p>\n<ul><li>one</li></ul>\n<i>x</i>\n",
        ),
        "attribute_entities": (
            'import html.*\nprint html.render(<p title="&quot;&amp;">&#x1F600; # {{ok}}</p>)',
            '<p title="&quot;&amp;">😀 # {ok}</p>\n',
        ),
    }
)

POSITIVE.update(
    {
        "operator_strings": (
            'print "/"\nprint "not"\nprint ")"\nprint "end"\nprint "="',
            "/\nnot\n)\nend\n=\n",
        ),
        "default_scope": (
            "int seed = 3\nclass C\nint n = seed\nend\nfunction make() returns C\nint seed = 9\nreturn C()\nend\nprint make().n",
            "3\n",
        ),
        "iterable_once": (
            'function values() returns int[]\nprint "once"\nreturn [1, 2]\nend\nfor item in values() do\nprint item\nend',
            "once\n1\n2\n",
        ),
        "array_alias": ("int[] a = [1]\nvar b = a\nb[0] = 4\nprint a[0]", "4\n"),
        # SQLite is compiled into the runtime; this needs no system library.
        "sqlite_bundled": (
            'import sqlite\nvar db = sqlite.open(":memory:")\n'
            'db.execute("create table t (id integer primary key, name text, score real)")\n'
            'print db.execute("insert into t (name, score) values (?, ?), (?, ?)", "ann", 1.5, "bo", null)\n'
            'print db.last_insert_id()\nprint db.query("select * from t where id >= ? order by id", 1)\n'
            'try\n    db.execute("select * from missing")\ncatch DatabaseError e\n    print e.message\nend',
            '2\n2\n[{"id":1,"name":"ann","score":1.5},{"id":2,"name":"bo","score":null}]\n'
            "no such table: missing\n",
        ),
    }
)

POSITIVE.update(
    {
        "reentrant_string": (
            'string name = "before"\nfunction replace() returns string\nname = "after"\nreturn "!"\nend\nprint name + replace()\nprint name',
            "before!\nafter\n",
        ),
        "reentrant_array": (
            "int[] a = [1]\nvar old = a\nfunction replace() returns int\na = [2]\nreturn 3\nend\na[0] = replace()\nprint a[0]\nprint old[0]",
            "2\n3\n",
        ),
        "reentrant_field": (
            'class User\nstring name\nend\nvar user = User("before")\nfunction replace() returns string\nuser.name = "after"\nreturn "!"\nend\nprint user.name + replace()\nprint user.name',
            "before!\nafter\n",
        ),
    }
)

POSITIVE.update(
    {
        "not_precedence": (
            "print not 1 == 2\nprint not 1 < 2\nprint not false and true",
            "true\nfalse\ntrue\n",
        ),
        "float_division": (
            "float a = float(7.0)\nfloat b = float(2.0)\nprint typeof(a / b)\nprint a / b",
            "float\n3.5\n",
        ),
    }
)

POSITIVE.update(
    {
        "numeric_strings": (
            'print int("42")\nprint u64("18446744073709551615")\nprint double("3.5")',
            "42\n18446744073709551615\n3.5\n",
        )
    }
)

POSITIVE.update(
    {
        "literal_postfix": (
            'import html.*\nprint "abc".length\nprint(<p />.tag)\nprint([3, 4][0])',
            "3\np\n3\n",
        ),
        "json_default_scope": (
            'int seed = 3\nclass C\nint n = seed\nend\nfunction make() returns C\nint seed = 9\nreturn C.from_json("{{}}")\nend\nprint make().n',
            "3\n",
        ),
    }
)

POSITIVE.update(
    {
        "print_markup_argument": (
            "import html.*\nprint <h1>Hello, World!</h1>",
            "<h1>Hello, World!</h1>\n",
        ),
        "print_markup_parenthesized": (
            "import html.*\nprint (<h1>Hello, World!</h1>)\nprint(<h1>Hello, World!</h1>)",
            "<h1>Hello, World!</h1>\n<h1>Hello, World!</h1>\n",
        ),
        "print_nested_markup": (
            "import html.*\nprint <div><h1>Hello</h1><p>World!</p></div>\nprint(<div><span>Nested</span></div>)",
            "<div><h1>Hello</h1><p>World!</p></div>\n<div><span>Nested</span></div>\n",
        ),
        "print_fragments": (
            "import html.*\nprint <><h1>Hello</h1><p>World!</p></>\nprint(<><b>one</b><i>two</i></>)\nprint <>plain &amp; text</>\nprint <> </>\nprint <></>",
            "<h1>Hello</h1><p>World!</p>\n<b>one</b><i>two</i>\nplain &amp; text\n \n\n",
        ),
        "markup_argument_calls": (
            "import html.*\nfunction echo(element value) returns element\nreturn value\nend\nfunction join(element left, fragment right) returns fragment\nreturn <>{left}{right}</>\nend\nvar emit = echo\nprint emit(<h1>alias</h1>)\nemit <h1>discarded</h1>\nvar tree = echo <p>declaration</p>\nprint tree\ntree = echo <p>assignment</p>\nprint tree\nvar nodes = join <b>left</b>, <><i>right</i></>\nprint nodes\nprint(join(<b>explicit</b>, <><i>calls</i></>))",
            "<h1>alias</h1>\n<p>declaration</p>\n<p>assignment</p>\n<b>left</b><i>right</i>\n<b>explicit</b><i>calls</i>\n",
        ),
        "markup_member_argument": (
            "import html.*\nclass Output\nfunction show(element value) returns void\nprint value\nend\nend\nvar out = Output()\nout.show <p>member</p>\nout.show(<p>explicit member</p>)",
            "<p>member</p>\n<p>explicit member</p>\n",
        ),
        "markup_formatting": (
            'import html.*\nvar tree = <h1>Hello &amp; World!</h1>\nvar fragment = <><b>A</b><i>B</i></>\nprint string(tree)\nprint string(fragment)\nprint "Tree: {tree}"\nprint "Fragment: {fragment}"\nprint html.render(tree)\nprint html.render(fragment)\nprint tree',
            "<h1>Hello &amp; World!</h1>\n<b>A</b><i>B</i>\nTree: <h1>Hello &amp; World!</h1>\nFragment: <b>A</b><i>B</i>\n<h1>Hello &amp; World!</h1>\n<b>A</b><i>B</i>\n<h1>Hello &amp; World!</h1>\n",
        ),
        "print_markup_escaping": (
            'import html.*\nvar text = "<>&\\"\'"\nprint <p title={text}>{text} &amp; &#x1F600;</p>\nprint(<><span title="&quot;&amp;">&lt;safe&gt;</span>{text}</>)\nprint <p>{string(<b>A &amp; B</b>)}</p>',
            '<p title="&lt;&gt;&amp;&quot;&#39;">&lt;&gt;&amp;&quot;&#39; &amp; 😀</p>\n<span title="&quot;&amp;">&lt;safe&gt;</span>&lt;&gt;&amp;&quot;&#39;\n<p>&lt;b&gt;A &amp;amp; B&lt;/b&gt;</p>\n',
        ),
        "markup_comparison_boundary": (
            "import html.*\nint a = 1\nint b = 2\nprint a<b\nprint a <b and b>a\nif a<b do\nprint <p>comparison</p>\nend\nprint <p>{a <b}</p>",
            "true\ntrue\n<p>comparison</p>\n<p>true</p>\n",
        ),
        "markup_temporary_arc": (
            'import html.*\nfunction make(int n) returns element\nreturn <p>{n}</p>\nend\nvar retained = make(7)\nint i = 0\nint total = 0\nwhile i < 2000 do\nvar text = string(make(i))\ntotal += len(text)\ni += 1\nend\nprint total\nprint retained\nprint retained\nprint "{make(9)}"',
            "20890\n<p>7</p>\n<p>7</p>\n<p>9</p>\n",
        ),
    }
)

POSITIVE.update(
    {
        "markup_self_closing_component": (
            "import html.*\ncomponent Label = <p>{attr inner}</p>\nprint <br />\nprint <input disabled={true} />\nprint <Label>component</Label>",
            '<br>\n<input disabled="">\n<p>component</p>\n',
        )
    }
)

POSITIVE.update(
    {
        "fragment_element_render": (
            "import html.*\nelement page = <><h1>Hello</h1><p>world</p></>\nprint page.render()\nfragment nodes = <><b>A</b><i>B</i></>\nprint nodes.render()",
            "<h1>Hello</h1><p>world</p>\n<b>A</b><i>B</i>\n",
        ),
        "dynamic_arrays": (
            'int[] a = []\na.push(1)\na.push(2)\nvar alias = a\nprint a.pop()\nprint alias.length\na.clear()\nprint len(alias)\nstring[] words = []\nwords.push("retained")\nprint words.pop()',
            "2\n1\n0\nretained\n",
        ),
        "maps": (
            'map<string,int> scores = {"a": 1}\nscores["b"] = 2\nscores["a"] += 3\nprint scores["a"]\nprint "b" in scores\nfor key in scores do\nprint "{key}: {scores[key]}"\nend\nprint scores.remove("a")\nprint scores.remove("missing")\nprint len(scores.keys())\nscores.clear()\nprint len(scores)',
            "4\ntrue\na: 4\nb: 2\ntrue\nfalse\n1\n0\n",
        ),
        "map_values_arc": (
            'map<int,string[]> values = {}\nvalues[1] = ["hello"]\nvalues[1].push("world")\nvar saved = values[1]\nvalues.remove(1)\nprint saved.pop()\nprint saved.pop()',
            "world\nhello\n",
        ),
        "tuples": (
            '[int,string] pair = [42,"answer"]\nprint pair[0]\nprint pair[1]\npair[1] = "changed"\nprint pair[1]\nvar inferred = [true, "yes", [1,2]]\nprint inferred[0]\nprint inferred[1]\nprint inferred[2][1]\nprint len(pair)',
            "42\nanswer\nchanged\ntrue\nyes\n2\n2\n",
        ),
        "typed_errors": (
            'import fs\ntry\nvar text = fs.read("missing-file.txt")\nprint text\ncatch FileError error\nprint error.message\nfinally\nprint "done"\nend',
            "cannot read 'missing-file.txt'\ndone\n",
        ),
        "error_propagation": (
            'function bad() returns int\nint[] a = []\nreturn a[0]\nend\ntry\nprint bad()\ncatch IndexError error\nprint "caught: {error}"\nfinally\nprint "finally"\nend\nprint "after"',
            "caught: index out of bounds\nfinally\nafter\n",
        ),
        "custom_errors": (
            'class Problem\nstring message\nend\nfunction fail() returns void\nthrow Problem("custom")\nend\ntry\nfail()\ncatch Problem problem\nprint problem.message\nend\ntry\nthrow "message"\ncatch string message\nprint message\nend',
            "custom\nmessage\n",
        ),
        "finally_return": (
            'function value() returns string\ntry\nreturn "retained"\nfinally\nprint "cleanup"\nend\nend\nprint value()',
            "cleanup\nretained\n",
        ),
        "finally_nested": (
            'try\ntry\nthrow RuntimeError("bad")\nfinally\nprint "inner"\nend\ncatch RuntimeError error\nprint error\nfinally\nprint "outer"\nend',
            "inner\nbad\nouter\n",
        ),
        "finally_loop_exit": (
            'int i=0\nwhile i<3 do\ntry\ni+=1\nif i==1 do\ncontinue\nend\nbreak\nfinally\nprint "cleanup {i}"\nend\nend',
            "cleanup 1\ncleanup 2\n",
        ),
        "finally_override": (
            'function value() returns string\ntry\nreturn "old"\nfinally\nreturn "new"\nend\nend\nprint value()\ntry\ntry\nthrow "old"\nfinally\nthrow "new"\nend\ncatch string message\nprint message\nend',
            "new\nnew\n",
        ),
        "results": (
            'function good() returns Result<int,string>\nreturn Result.ok(42)\nend\nResult<int,string> bad = Result.error("no")\nvar answer = good()\nprint answer.is_ok\nprint answer.unwrap()\nprint bad.is_error()\nprint bad.error()\ntry\nprint bad.unwrap()\ncatch ResultError error\nprint "caught"\nend',
            "true\n42\ntrue\nno\ncaught\n",
        ),
        "arc_scope_cleanup": (
            'import testing\nint before = testing.live_objects()\nif true do\nvar words = ["a", "b"]\nend\nprint testing.live_objects() == before\ntry\nvar words = ["c"]\nthrow RuntimeError("bad")\ncatch RuntimeError error\nprint error\nend\nprint testing.live_objects() == before',
            "true\nbad\ntrue\n",
        ),
        "error_numeric": (
            'try\nint n=9223372036854775807\nprint n+1\ncatch NumericError error\nprint "overflow caught"\nend\ntry\nint x=int("bad")\ncatch NumericError error\nprint "cast caught"\nend',
            "overflow caught\ncast caught\n",
        ),
    }
)

POSITIVE.update(
    {
        "collection_range": (
            "import collections\nvar a=collections.range(2,5)\nfor n in a do\nprint n\nend\nprint len(collections.range(4,2))",
            "2\n3\n4\n0\n",
        ),
        "nested_tuple_array": (
            '[int,string][] pairs=[]\npairs.push([1,"one"])\nprint pairs[0][1]',
            "one\n",
        ),
        "primitive_throw": (
            'try\nthrow 42\ncatch int n\nprint n\nend\ntry\nthrow [1,"pair"]\ncatch [int,string] pair\nprint pair[1]\nend',
            "42\npair\n",
        ),
        "catch_order": (
            'try\nthrow FileError("missing")\ncatch NumericError wrong\nprint "bad"\ncatch FileError error\nprint error\nfinally\nprint "cleanup"\nend\ntry\nthrow RuntimeError("all")\ncatch error\nprint error.message\nend',
            "missing\ncleanup\nall\n",
        ),
        "finally_inner_catch": (
            'function value() returns string\ntry\nreturn "retained"\nfinally\ntry\nthrow "ignored"\ncatch string message\nprint message\nend\nend\nend\nprint value()',
            "ignored\nretained\n",
        ),
        "finally_error_scope": (
            'import testing\nint before=testing.live_objects()\ntry\ntry\nthrow RuntimeError("old")\nfinally\nthrow RuntimeError("new")\nend\ncatch RuntimeError e\nprint e\nend\nprint testing.live_objects()==before',
            "new\ntrue\n",
        ),
        "reentrant_custom_render": (
            'string text="before"\nclass Callback\nfunction render() returns string\ntext="after"\nreturn "!"\nend\nend\nvar obj=Callback()\nprint text+obj.render()\nprint text',
            "before!\nafter\n",
        ),
        "error_array_pop": (
            'int[] a=[]\ntry\nprint a.pop()\ncatch IndexError error\nprint "empty"\nend\nmap<string,int> m={}\ntry\nprint m["missing"]\ncatch KeyError error\nprint "key"\nend',
            "empty\nkey\n",
        ),
    }
)

POSITIVE.update(
    {
        "fs_result": (
            'import fs\nvar failed=fs.try_read("not-here.txt")\nprint failed.is_error()\nprint failed.error().message\nfs.write("found.txt","ok")\nvar good=fs.try_read("found.txt")\nprint good.unwrap()',
            "true\ncannot read 'not-here.txt'\nok\n",
        )
    }
)

POSITIVE.update(
    {
        "rethrow": (
            'try\ntry\nthrow FileError("again")\ncatch error\nthrow error\nend\ncatch FileError error\nprint error\nend',
            "again\n",
        ),
        "map_assignment_exception": (
            'map<string,int> m={}\nfunction fail() returns int\nthrow RuntimeError("failed")\nend\ntry\nm["x"]=fail()\ncatch RuntimeError error\nprint "caught"\nend\nprint "x" in m\nm["x"]=3\nfunction remove() returns int\nm.clear()\nreturn 4\nend\nm["x"]+=remove()\nprint m["x"]',
            "caught\nfalse\n7\n",
        ),
        "finally_break_cleanup": (
            'import testing\nint before=testing.live_objects()\nwhile true do\ntry\nthrow RuntimeError("old")\nfinally\nbreak\nend\nend\nprint testing.live_objects()==before',
            "true\n",
        ),
    }
)

POSITIVE.update(
    {
        "fragment_file_original": (
            'import fs\nimport html.*\nelement page=<><h1>Hello, World!</h1><p>Welcome to Wednesware!</p><p>Enjoy your stay!</p></>\nfs.write "output.txt", page.render()\nprint fs.read("output.txt")',
            "<h1>Hello, World!</h1><p>Welcome to Wednesware!</p><p>Enjoy your stay!</p>\n",
        ),
        "tuple_constant_expression": (
            '[int,string] pair=[42,"answer"]\nprint pair[1-1]\nprint pair[2//2]',
            "42\nanswer\n",
        ),
    }
)

POSITIVE.update(
    {
        "module_initialization_error": (
            'function read() returns string\nreturn name\nend\ntry\nprint read()\ncatch RuntimeError error\nprint "initialization caught"\nend\nstring name="ready"\nprint read()',
            "initialization caught\nready\n",
        )
    }
)

POSITIVE.update(
    {
        "typed_error_messages": (
            'import testing\ntry\ntesting.assert(false,"JSON read overflow")\ncatch AssertionError error\nprint error.message\nend',
            "assertion failed: JSON read overflow\n",
        )
    }
)

POSITIVE.update(
    {
        "iterable_error_cleanup": (
            'import testing\nint before=testing.live_objects()\ntry\nfor text in ["temporary"] do\nthrow RuntimeError("loop")\nend\ncatch RuntimeError error\nprint error\nend\nprint testing.live_objects()==before',
            "loop\ntrue\n",
        )
    }
)

POSITIVE.update(
    {
        "zero_parameter_declaration": (
            'function main returns void\nprint "Hello, World!"\nend\nmain',
            "Hello, World!\n",
        ),
        "zero_parameter_inference": (
            "function answer\nreturn 42\nend\nfunction main\nprint answer()\nend\nmain()",
            "42\n",
        ),
        "zero_parameter_methods": (
            "class Counter\nint count=0\nfunction increment returns void\nthis.count+=1\nend\nfunction value\nreturn this.count\nend\nend\nvar counter=Counter()\ncounter.increment\nprint counter.value()",
            "1\n",
        ),
    }
)

POSITIVE.update(
    {
        "web_wait_empty": (
            'import web\nweb.wait()\nprint "no listeners"',
            "no listeners\n",
        )
    }
)

POSITIVE.update(
    {
        "format_nested_collections": (
            'map<string,int[]> values={"a":[1,2],"empty":[]}\nprint string(values)\nprint values\nvar tuple_value=[true,"x",values]\nprint string(tuple_value)\nprint "Nested: {values}"\n',
            '{"a": [1, 2], "empty": []}\n{"a": [1, 2], "empty": []}\n(true, "x", {"a": [1, 2], "empty": []})\nNested: {"a": [1, 2], "empty": []}\n',
        ),
        "format_class_result_null": (
            'class User\nstring name\nint age\nend\nvar user=User("Danny",15)\nprint string(user)\nResult<int,string> result=Result.error("no")\nprint result\nstring? missing=null\nprint [missing]\nmap<bool,u64> large={true:u64("18446744073709551615")}\nprint large\n',
            'User(name="Danny", age=15)\nResult.error("no")\n[null]\n{true: 18446744073709551615}\n',
        ),
        "collection_casts_atomic_strings": (
            'print array("hello")\nprint tuple("hello")\nprint array(42)\nprint tuple([1,2,3])\nprint array(tuple([1,2,3]))\nprint tuple()\narray<string> empty=array()\nmap<string,int> none=map()\nprint empty\nprint none\n',
            '["hello"]\n("hello",)\n[42]\n(1, 2, 3)\n[1, 2, 3]\n()\n[]\n{}\n',
        ),
        "nested_collection_casts": (
            'array<int> numbers=array<int>(["1","2"])\nprint numbers\narray<array<int>> rows=array<array<int>>([["1","2"],["3"]])\nprint rows\narray<string> words=array<string>([[1,2],[3]])\nprint words\nprint int(array(array("42")))\nprint bool("false")\nprint bool(2)\nprint bool(array<int>())\nstring? missing=null\nprint bool(missing)\narray<string> nullable=array<string>([missing])\nprint nullable\n',
            '[1, 2]\n[[1, 2], [3]]\n["[1, 2]", "[3]"]\n42\nfalse\ntrue\nfalse\nfalse\n["null"]\n',
        ),
        "map_collection_casts": (
            'map<string,int> scores=map<string,int>([["a","1"],["b","2"]])\nprint scores\nprint array(scores)\nprint tuple(scores)\nprint map(array(scores))\nvar pairs=[ ["a",1], ["b",2] ]\nprint map(pairs)\n',
            '{"a": 1, "b": 2}\n[("a", 1), ("b", 2)]\n(("a", 1), ("b", 2))\n{"a": 1, "b": 2}\n{"a": 1, "b": 2}\n',
        ),
        "collection_shallow_copy": (
            "var original=[[1]]\nvar copy=array(original)\ncopy.push([2])\ncopy[0].push(3)\nprint original\nprint copy\n",
            "[[1, 3]]\n[[1, 3], [2]]\n",
        ),
        "repetition": (
            'var array_value=[1,2]\nprint array_value*3\nprint 2*array_value\nprint "ab"*3\nprint 2*"x"\nprint [1,"x"]*2\nprint [1,2]*0\nint[] empty=[]\nprint len(empty*9223372036854775807)\nprint len(""*9223372036854775807)\n',
            '[1, 2, 1, 2, 1, 2]\n[1, 2, 1, 2]\nababab\nxx\n(1, "x", 1, "x")\n[]\n0\n0\n',
        ),
        "ranges": (
            "print 1..3\nprint 1..<3\nprint -2..1\nprint 2..2\nprint 2..<2\nprint 4..1\nint start=2\nint finish=4\nvar runtime_range=start..finish\nprint runtime_range[1]\nprint typeof(runtime_range)\nfor value in runtime_range do\nprint value\nend\nprint 3 in runtime_range\nprint((1..<3)*2)\nprint 1..1+2\n",
            "(1, 2, 3)\n(1, 2)\n(-2, -1, 0, 1)\n(2,)\n()\n()\n3\ntuple<int>\n2\n3\n4\ntrue\n(1, 2, 1, 2)\n(1, 2, 3)\n",
        ),
        "cast_errors": (
            'try\nprint int([1,2])\ncatch CastError error\nprint "size"\nend\ntry\nprint bool("maybe")\ncatch CastError error\nprint "bool"\nend\ntry\nprint array<i8>(["256"])\ncatch NumericError error\nprint "narrow"\nend\ntry\nprint [1]*-1\ncatch NumericError error\nprint "negative"\nend\ntry\nprint -9223372036854775808..9223372036854775807\ncatch NumericError error\nprint "range"\nend\n',
            "size\nbool\nnarrow\nnegative\nrange\n",
        ),
        "dom_query": (
            'import html.*\nvar tree=<div id="root"><h1 id="main-title">Title</h1><section class="card"><p class="lead">First</p><p>Second</p></section><p>Other</p></div>\nprint tree.query("#main-title").text_content\nprint tree.get_by_id("main-title").tag\narray<element> cards=tree.query_all(".card p")\nfor item in cards do\nprint item.text_content\nend\nprint len(html.query_all(tree,".card > p"))\nprint html.query(tree,".missing")==null\nprint tree.query("#root")==null\nprint tree.matches("div#root")\n',
            "Title\nh1\nFirst\nSecond\n2\ntrue\ntrue\ntrue\n",
        ),
        "dom_selectors": (
            'import html.*\nvar root=<><p id="one" class="card primary" data-state="ready now">A</p><section><p class="card" data-state="ready">B</p></section></>\nprint len(root.query_all("p.card.primary, #one"))\nprint len(root.query_all("[data-state]"))\nprint len(root.query_all("p[data-state~=ready]"))\nprint root.query("section > p.card").text_content\nprint root.query("#one").matches("P.card#one")\ntry\nroot.query("p:hover")\ncatch SelectorError error\nprint "unsupported"\nend\n',
            "1\n2\n2\nB\ntrue\nunsupported\n",
        ),
        "dom_attributes_and_classes": (
            'import html.*\nvar node=<div />\nnode.id="main-title"\nnode.class_name="card"\nprint node.id\nprint node.has_class("card")\nprint node.add_class("active")\nprint node.add_class("active")\nprint node.toggle_class("card")\nprint node.class_name\nnode.set_attribute("data-label","<safe>")\nprint node.get_attribute("data-label")\nprint node.has_attribute("data-label")\nprint node.remove_attribute("data-label")\nprint node.get_attribute("data-label")==null\nprint node\n',
            'main-title\ntrue\ntrue\nfalse\nfalse\nactive\n<safe>\ntrue\ntrue\ntrue\n<div id="main-title" class="active"></div>\n',
        ),
        "dom_mutation_and_aliases": (
            'import html.*\nvar root=<div><p id="text">old</p></div>\nvar node=root.query("#text")\nnode.text_content="<new> & safe"\nprint root\nroot.append(<span>last</span>)\nroot.prepend("first")\nprint root.text_content\nprint len(root.children)\nprint root.remove_child(node)\nprint node.text_content\nprint root.inner_html\nroot.clear()\nprint root\n',
            '<div><p id="text">&lt;new&gt; &amp; safe</p></div>\nfirst<new> & safelast\n2\ntrue\n<new> & safe\nfirst<span>last</span>\n<div></div>\n',
        ),
        "dom_clone_and_fragment_children": (
            'import html.*\nvar root=<div><><p>one</p><p>two</p></></div>\nprint len(root.children)\nvar copy=root.clone()\ncopy.query("p").set_text("changed")\nprint root\nprint copy\nprint root.clone(false)\ntry\nroot.append(root)\ncatch RuntimeError error\nprint "cycle"\nend\n',
            "2\n<div><p>one</p><p>two</p></div>\n<div><p>changed</p><p>two</p></div>\n<div></div>\ncycle\n",
        ),
        "dom_nullable": (
            'import html.*\nvar root=<div />\nelement? missing=root.query("p")\nprint string(missing)\nprint bool(missing)\ntry\nmissing.set_text("bad")\ncatch CastError error\nprint "null"\nend\n',
            "null\nfalse\nnull\n",
        ),
        "reentrant_component": (
            'import html.*\nstring text="before"\nfunction replace returns string\ntext="after"\nreturn "!"\nend\ncomponent SideEffect=<p>{replace()}</p>\nprint text+html.render(<SideEffect />)\nprint text\n',
            "before<p>!</p>\nafter\n",
        ),
    }
)

POSITIVE.update(
    {
        "dom_result_ownership": (
            'import html.*\nfunction detached returns element?\nvar root=<div><p id="owned">retained</p></div>\nreturn root.query("#owned")\nend\nvar node=detached()\nprint node.text_content\nvar root=<div><p>one</p><p>two</p></div>\nvar snapshot=root.query_all("p")\nroot.clear()\nfor item in snapshot do\nprint item.text_content\nend\n',
            "retained\none\ntwo\n",
        ),
        "dom_attribute_selector_escaping": (
            'import html.*\nvar root=<div><p data-label="a &amp; b" class="card small">&lt;text&gt;</p></div>\nprint root.query("[data-label=\\"a & b\\"]").text_content\nprint root.query(".car")==null\nprint root.query(".card.small").tag\nhtml.set_text(root.query("p"),"<script>&")\nprint html.inner_html(root)\n',
            '<text>\ntrue\np\n<p data-label="a &amp; b" class="card small">&lt;script&gt;&amp;</p>\n',
        ),
        "dom_safety_errors": (
            'import html.*\nvar root=<div><section /></div>\ntry\nroot.query("section").append(root)\ncatch RuntimeError error\nprint "cycle"\nend\ntry\nroot.query("[id=")\ncatch SelectorError error\nprint "selector"\nend\ntry\nroot.set_attribute("bad name","x")\ncatch RuntimeError error\nprint "attribute"\nend\nvar br=<br />\ntry\nbr.set_text("bad")\ncatch RuntimeError error\nprint "void"\nend\nprint root\n',
            "cycle\nselector\nattribute\nvoid\n<div><section></section></div>\n",
        ),
        "format_cycle_checked": (
            "class Node\nNode? next=null\nend\nvar node=Node()\nnode.next=node\nprint string(node)\nnode.next=null\n",
            "Node(next=<cycle>)\n",
        ),
        "empty_tuple_repetition": (
            "int count=3\nprint tuple()*9223372036854775807\n[int,int] pair=[1,2]\nprint pair*count\n",
            "()\n(1, 2, 1, 2, 1, 2)\n",
        ),
        "checked_nested_cast_failure": (
            'try\nprint map<string,int>([["a","1"],["bad","oops"]])\ncatch NumericError error\nprint "value"\nend\ntry\nprint map<string,int>([["one"]])\ncatch CastError error\nprint "pair"\nend\narray<int> original=[1,2]\nprint original\n',
            "value\npair\n[1, 2]\n",
        ),
        "format_nested_escaping": (
            'print string(["a\\n\\"b",[true,false]])\n',
            '("a\\n\\"b", [true, false])\n',
        ),
    }
)

POSITIVE.update(
    {
        "boolean_nested_casts": (
            'array<bool> values=array<bool>(["true","false"])\nprint values\nprint true in values\nmap<bool,int> m=map<bool,int>([["true",1]])\nprint m[true]\nprint m.keys()',
            "[true, false]\ntrue\n1\n[true]\n",
        ),
        "html_tag_value_namespace": (
            'import html.*\nvar div=<div>content</div>\nprint div\nfunction p returns string\nreturn "function"\nend\nprint <p>{p()}</p>',
            "<div>content</div>\n<p>function</p>\n",
        ),
    }
)

POSITIVE.update(
    {
        "dom_fragment_child_removal": (
            "import html.*\nvar root=<div><><p>one</p><p>two</p></></div>\nprint root.remove_child(root.children[0])\nprint root",
            "true\n<div><p>two</p></div>\n",
        ),
        "dom_attributes_snapshot": (
            'import html.*\nvar node=<p id="title" class="card">text</p>\nvar attrs=node.attributes\nprint attrs\nattrs["id"]="snapshot"\nprint node.id\nprint html.attributes(node)["class"]',
            '{"id": "title", "class": "card"}\ntitle\ncard\n',
        ),
        "optional_singleton_casts": (
            'import html.*\nvar root=<div><p>one</p></div>\nprint array(root.query("p"))\nprint array(root.query("missing"))\nprint tuple(root.query("missing"))',
            "[<p>one</p>]\n[null]\n(null,)\n",
        ),
        "typed_tuple_cast": (
            '[int,string] pair=tuple(["42",2])\nprint pair\ntuple<int> values=tuple<int>(["1","2"])\nprint values[1]',
            '(42, "2")\n2\n',
        ),
    }
)

POSITIVE.update(
    {
        "fragment_attribute_error": (
            'import html.*\nvar root=<></>\ntry\nroot.set_attribute("id","hidden")\ncatch RuntimeError error\nprint "fragment"\nend',
            "fragment\n",
        )
    }
)

POSITIVE.update(
    {
        "json_value_collection_cast": (
            'import json as j\nj.value value=j.parse("{{\\"x\\":1}}")\nprint string(value)\nprint array(value)',
            '{"x":1}\n[{"x":1}]\n',
        )
    }
)


def fly_string(value):
    return json.dumps(value, ensure_ascii=False).replace("{", "{{").replace("}", "}}")


POSITIVE.update(
    {
        "process_exit_status": (
            'import os as system\nprint system.shell("exit 7")\nprint system.shell("exit 0")',
            "7\n0\n",
        ),
        "process_shell_operators": (
            'import os\nprint os.shell("echo left&&echo right")',
            "left\nright\n0\n",
        ),
        "process_arguments": (
            'import os\nprint "before"\nprint os.command(['
            + fly_string(sys.executable)
            + ', "-X", "utf8", "-c", '
            + fly_string("import sys; print(repr(sys.argv[1:])); sys.exit(9)")
            + ', "a b", "", "a\\"b", "tail\\\\", "é", "$HOME; echo nope"])',
            "before\n"
            + repr(["a b", "", 'a"b', "tail\\", "é", "$HOME; echo nope"])
            + "\n9\n",
        ),
        "process_failures": (
            (
                "import os\nimport testing\nvar base=testing.live_objects()\n"
                "for i in 0..<5 do\n"
                'try\nos.command([])\ncatch ProcessError error\nprint "empty"\nend\n'
                'try\nos.command(["flywheel-no-such-executable-314159"])\ncatch ProcessError error\nprint "missing"\nend\n'
                'try\nos.command(["", "arg"])\ncatch ProcessError error\nprint "name"\nend\n'
                'try\nos.shell("exit 0\\u{0}ignored")\ncatch ProcessError error\nprint "nul"\nend\n'
                'try\nos.command(["echo", "arg\\u{0}hidden"])\ncatch ProcessError error\nprint "arg-nul"\nend\n'
                "end\nprint testing.live_objects()==base"
            ),
            "empty\nmissing\nname\nnul\narg-nul\n" * 5 + "true\n",
        ),
    }
)

POSITIVE.update(
    {
        "desktop_values": (
            """import desktop as gui
import html.*
import testing
var base=testing.live_objects()
function make returns gui.window
    gui.Window view=gui.Window("Hello",480,320)
    view.load(<><h1>Hello &amp; World</h1><p>{"<text>"}</p></>)
    return view
end
function check returns void
    var window=make()
    print typeof(window)
    print string(window)
    print testing.live_objects()>base
    window.load(<p>Replacement</p>)
    print testing.live_objects()>base
    gui.window? optional=window
    optional.load(<p>Nullable alias</p>)
    var defaults=gui.window()
    print defaults
end
check()
print testing.live_objects()==base""",
            'desktop.window\ndesktop.window("Hello")\ntrue\ntrue\ndesktop.window("Flywheel")\ntrue\n',
        ),
        "desktop_invalid_values": (
            """import desktop
import html.*
import testing
var base=testing.live_objects()
for n in [0,-1,2147483648] do
    try
        var bad=desktop.window("bad",n,200)
    catch DesktopError error
        print "size"
    end
end
try
    var bad=desktop.window("nul\\u{0}")
catch DesktopError error
    print "title"
end
function invalid_html returns void
    var window=desktop.window()
    try
        window.load(<p>{"nul\\u{0}"}</p>)
    catch DesktopError error
        print "html"
    end
end
invalid_html()
print testing.live_objects()==base""",
            "size\nsize\nsize\ntitle\nhtml\ntrue\n",
        ),
    }
)

POSITIVE.update(
    {
        "bare_desktop_constructors": (
            """import desktop as gui
import html.*
import testing
var base=testing.live_objects()
function check returns void
    var Window=gui.window
    print Window
    print typeof(Window)
    var window=gui.window()
    print typeof(window)
    window.load(<h1>Hello, World!</h1>)
    var named=gui.window "my-window"
    print named
    var called=gui.window("my-window", 480, 320)
    print called
    print testing.live_objects()>=base+3
    var explicit=Window("Custom",480,320)
    print explicit
    var alias=Window
    var other=alias()
    other.load(<><p>Fragment</p></>)
    var outer=alias "Outer"
    print outer
    gui.window typed=gui.Window()
    print typed
    var grouped=((gui.Window))
    print grouped
    var direct=(gui.window)()
    print direct
    print bool(gui.window)
end
check()
print testing.live_objects()==base""",
            '<class desktop.window>\nclass:desktop.window\ndesktop.window\ndesktop.window("my-window")\ndesktop.window("my-window")\ntrue\ndesktop.window("Custom")\ndesktop.window("Outer")\ndesktop.window("Flywheel")\n<class desktop.window>\ndesktop.window("Flywheel")\ntrue\ntrue\n',
        ),
        "bare_class_constructor_references": (
            """import testing
class Person
    string name="Default"
end
function answer returns int
    return 42
end
var Class=Person
print Class
var person=Person()
print person.name
var explicit=Class("Custom")
print explicit.name
var outer=Class "Outer"
print outer.name
var defaults=Class()
print defaults.name
var grouped=(Person)
print grouped
var reference=answer
print reference()
print (answer)
print((1+2)*3)""",
            "<class Person>\nDefault\nCustom\nOuter\nDefault\n<class Person>\n42\n<function answer>\n9\n",
        ),
    }
)

POSITIVE.update(
    {
        "grouped_zero_argument_statements": (
            """import desktop
import testing
var base=testing.live_objects()
class Counter
    int value=0
    function increment returns void
        this.value+=1
    end
end
function hello returns void
    print "called"
end
function check returns void
    var counter=Counter()
    counter.increment
    (counter.increment)
    ((counter.increment))
    print counter.value
    hello
    (hello)
    var callback=hello
    (callback)
end
check()
print testing.live_objects()==base""",
            "3\ncalled\ncalled\ncalled\ntrue\n",
        ),
    }
)

POSITIVE.update(
    {
        "closures_higher_order": (
            """function double(int x) returns int
    return x * 2
end
function apply(function(int) returns int f, int x) returns int
    return f(x)
end
print apply(double, 21)
function run() returns void
    int base = 10
    var add = function(int x) returns int => x + base
    print add(5)
    print apply(add, 1)
    var nums = [1, 2, 3, 4, 5]
    print nums.map(function(int x) => x * x)
    print nums.filter(function(int x) => x % 2 == 1)
    print nums.reduce(0, function(int total, int x) => total + x)
    print nums.any(function(int x) => x > 4)
    print nums.all(function(int x) => x > 4)
    nums.each(function(int x)
        if x == 3 do
            print "three"
        end
    end)
    print nums.map(double)
    print nums.map(function(int n) returns string
        var label = "n"
        return label + string(n)
    end)
    array<function(int) returns int> ops = [double, add]
    for op in ops do
        print op(3)
    end
    var three = (function(int x) => x + 1)(2)
    print three
    print add.call(1)
    print typeof(add)
    print add
end
run()
function counter() returns function() returns int
    int[] count = [0]
    return function() returns int
        count[0] += 1
        return count[0]
    end
end
var next = counter()
next()
next
print next()""",
            '42\n15\n11\n[1, 4, 9, 16, 25]\n[1, 3, 5]\n15\ntrue\nfalse\nthree\n[2, 4, 6, 8, 10]\n["n1", "n2", "n3", "n4", "n5"]\n6\n13\n3\n11\nfunction(int) returns int\n<function>\n3\n',
        ),
        "which_filter": (
            """class Person
    string name
    int age
    bool admin = false
    function shout() returns string
        return this.name.upper()
    end
end

var people = [Person("Danny", 15), Person("Alice", 30, true), Person("Bob", 18)]
var adults = people which .age >= 18
print adults.length
for p in adults do
    print p.name
end
for p in people which .name == "Danny" do
    print p.age
end
var numbers = [4, 12, 7, 30, 11]
print numbers which > 10
print numbers which > 5 and < 12
print numbers which > 5 which < 12
var limit = 10
print numbers which >= limit
var big = numbers which > 10
print big.length
print numbers which % 2 == 0
print people which .admin
var plain = people which not .admin
print plain.length
var bob = people which .shout() == "BOB"
print bob[0].name
print [1, 2, 3] which in [2, 3, 4]
var s = {3, 1, 4, 1, 5}
print s which > 2
print ["a", "bb", "ccc"] which .length > 1
print numbers which > 100""",
            '2\nAlice\nBob\n15\n[12, 30, 11]\n[7, 11]\n[7, 11]\n[12, 30, 11]\n3\n[4, 12, 30]\n[Person(name="Alice", age=30, admin=true)]\n2\nBob\n[2, 3]\n[3, 4, 5]\n["bb", "ccc"]\n[]\n',
        ),
        "closure_fields_and_nesting": (
            """import testing
class Button
    string label
    function() returns void on_click = function() => print("default")
    function greeter() returns function(string) returns string
        return function(string who) returns string => "{this.label} greets {who}"
    end
end
function outer(int a) returns int
    var mid = function(int b) returns int
        var inner = function(int c) returns int => a + b + c
        return inner(100)
    end
    return mid(10)
end
function scenario() returns void
    var button = Button("OK")
    button.on_click()
    weak<Button> self = button
    button.on_click = function()
        var target = self.get()
        if target != null do
            print "clicked {target.label}"
        end
    end
    button.on_click()
    print button.greeter()("Ann")
    print outer(1)
    var fail = function(int x) returns int
        try
            if x > 1 do
                throw RuntimeError("too big")
            end
            return x
        finally
            print "finally {x}"
        end
    end
    print fail(1)
    try
        fail(2)
    catch RuntimeError error
        print error.message
    end
end
var before = testing.live_objects()
scenario()
print testing.live_objects() == before""",
            "default\nclicked OK\nOK greets Ann\n111\nfinally 1\n1\nfinally 2\ntoo big\ntrue\n",
        ),
        "weak_references": (
            """import testing
import html.*
class Node
    string name
    weak<Node> parent = null
    Node[] children = []
end
function tree() returns void
    var root = Node("root")
    var child = Node("child", root)
    root.children.push(child)
    var parent = child.parent.get()
    if parent != null do
        print parent.name
    end
    print child.parent.alive()
    print child.parent
end
var before = testing.live_objects()
tree()
print testing.live_objects() == before
weak<Node> temporary = weak(Node("temp"))
print temporary.alive()
print temporary.get() == null
print temporary
try
    print temporary.get().name
catch CastError error
    print error.message
end
var kept = Node("kept")
weak<Node> alias = kept
print alias.get().name
weak<element> page = weak(<p>hi</p>)
print page.alive()
var div = <div>x</div>
weak<element> view = div
print view.get()""",
            'root\ntrue\nweak(Node(name="root", parent=weak(null), children=[Node(name="child", parent=weak(<cycle>), children=[])]))\ntrue\nfalse\ntrue\nweak(null)\ncannot cast null to Node\nkept\nfalse\n<div>x</div>\n',
        ),
        "hashed_maps": (
            """map<string, int> words = {}
int i = 0
while i < 3000 do
    words["k" + string(i)] = i
    i += 1
end
int total = 0
for key in words do
    total += words[key]
end
print total
print words.remove("k1500")
print "k1500" in words
print words["k2999"]
words["k1500"] = -1
print words.keys()[2999]
print len(words)
map<int, string> small = {3: "c", 1: "a", 2: "b"}
print small.remove(1)
small[1] = "z"
small[3] = "C"
print small
small.clear()
small[7] = "x"
print small
map<bool, int> flags = {true: 1}
flags[false] = 0
print flags[false]
print map<string,int>([["a", "1"], ["b", "2"], ["a", "3"]])""",
            '4498500\ntrue\nfalse\n2999\nk1500\n3000\ntrue\n{3: "C", 2: "b", 1: "z"}\n{7: "x"}\n0\n{"a": 3, "b": 2}\n',
        ),
    }
)

DESKTOP_FAILURE = """import desktop
import html.*
import testing
var base=testing.live_objects()
function attempt returns void
    var window=desktop.window()
    window.load(<><h1>Test</h1></>)
    for i in 0..<2 do
        try
            (window.run)
        catch DesktopError error
            print "desktop error"
        finally
            print "cleanup"
        end
    end
end
attempt()
print testing.live_objects()==base"""

INPUT_CASES = {
    "lines": (
        (
            'import core\nprint input("Name: ")\nprint core.input()\nprint input()\n'
            "try\ninput()\ncatch InputError error\nprint error.message\nend"
        ),
        "é & text\r\n\nlast line",
        "Name: é & text\n\nlast line\nend of input\n",
    ),
    "empty": (
        (
            "import testing\nvar base=testing.live_objects()\n"
            "for i in 0..<5 do\ntry\nvar line=input()\n"
            'catch InputError error\nprint "eof"\nend\nend\nprint testing.live_objects()==base'
        ),
        "",
        "eof\n" * 5 + "true\n",
    ),
}

NEGATIVE = {
    "struct_recursive": ("struct Loop\n    Loop inner\nend", "contains itself"),
    "struct_reference_field": ("struct Bad\n    string name\nend", "struct fields are numbers"),
    "struct_method_assign": (
        "struct S\n    int n\n    function bump()\n        this.n += 1\n    end\nend",
        "works on a copy",
    ),
    "struct_temporary_assign": (
        "struct S\n    int n\nend\nfunction make() returns S\n    return S(1)\nend\nmake().n = 2",
        "field of a temporary S",
    ),
    "struct_generic": ("struct G<T>\n    T x\nend", "generic structs are not supported"),
    "struct_extends": ("struct S\n    int n\nend\nclass C extends S\nend", "structs cannot be extended"),
    "struct_implements": ("interface I\n    function f()\nend\nstruct S implements I\n    int n\nend", "structs cannot extend classes or implement interfaces"),
    "struct_constructor": ("struct S\n    int n\n    constructor(int n)\n    end\nend", "structs cannot declare constructors"),
    "struct_missing_field": ("struct S\n    int a\n    int b\nend\nvar s = S(1)", "missing field 'b' of struct S"),
    "struct_map_key": ("struct S\n    int n\nend\nmap<S, int> m = {}", "map keys must be"),
    "struct_const": ("struct S\n    int n\nend\nconst s = S(1)\ns.n = 2", "cannot assign to const 's'"),
    "struct_operator": ("struct S\n    int n\nend\nprint S(1) < S(2)", "struct S does not define operator <"),
    "float_from_variable": ("int n = 3\ndouble d = n", "cannot implicitly convert int to double"),
    "float_inexact_constant": ("double d = 9007199254740993", "cannot implicitly convert int to double"),
    "gc_threshold_type": ("import gc\ngc.threshold(1.5)", "gc.threshold expects a count"),
    "private_field": ("class A\n    private int x = 1\nend\nprint A().x", "private to class A"),
    "protected_field": (
        "class A\n    protected int x = 1\nend\nprint A().x",
        "protected: visible only in A and its subclasses",
    ),
    "inst_removed": ("class A\n    int x = 1\n    function f() returns int\n        return inst x\n    end\nend", "'inst' was removed: write this.x"),
    "init_removed": ("class A\n    function init()\n    end\nend", "constructors are declared with constructor"),
    "private_static": ("class A\n    private static int n = 1\nend\nprint A.n", "static member 'n' is private"),
    "ternary_else": ("print 1 if true", "needs 'else'"),
    "field_conflict": (
        "class A\n    int x = 1\nend\nclass B\n    int x = 2\nend\nclass C extends A, B\nend",
        "both declare a field 'x'",
    ),
    "inconsistent_mro": (
        "class A\nend\nclass B extends A\nend\nclass C extends A, B\nend\nprint C()",
        "inconsistent base class order",
    ),
    "markup_argument_mismatch": ("import html.*\nprint <p>bad</div>", "mismatched"),
    "markup_argument_unknown": ("print <h1>bad</h1>", "unknown tag"),
    "unknown_tag": ("var t = <p>test</p>", "unknown tag"),
    "missing_attr": (
        "import html.*\ncomponent C = <p>{attr user}</p>\nvar c = <C />",
        "missing required",
    ),
    "mismatch": ("import html.*\nvar t = <p>test</div>", "mismatched"),
    "markup_comment_unterminated": ("import html.*\nvar t = <p>a <!-- oops </p>", "unterminated markup comment"),
    "fragment_close": ("import html.*\nvar t = <p>test</>", "mismatched"),
    "null": ("string s = null", "cannot convert"),
    "wrong_type": ('int i = "text"', "cannot convert"),
    "undeclared": ("score = 5", "undeclared"),
    "if_do": ("if true\nprint 1\nend", "expected 'do'"),
    "else_do": ("if true\nprint 1\nelse\nprint 2\nend", "expected 'do'"),
    "case_do": ("match 1\ncase 1\nprint 1\nend", "expected 'do'"),
    "do": ("while true\nbreak\nend", "expected 'do'"),
    "nested_call": (
        "function add(int a, int b) returns int\nreturn a+b\nend\nprint add 2, 3",
        "nested calls",
    ),
    "for_binding": ("for (item in [1]) do\nend", "parentheses"),
    "fallthrough": (
        "function f() returns int\nif true do\nreturn 1\nend\nend",
        "return on all paths",
    ),
    "narrowing": ("int n = 100\ni8 x = n", "explicit checked cast"),
    "int_double": ("int n = 1\ndouble d = n", "explicit checked cast"),
    "const": ("const int n = 1\nn = 2", "const"),
    "truthiness": ("if 1 do\nend", "bool"),
    "break": ("break", "requires a loop"),
    "attr": ("print attr name", "component"),
    "attribute_type": ("import html.*\nvar t = <p style={true}>x</p>", "requires a string or number"),
    "attribute_unknown": (
        'import html.*\nvar t = <p bogus="x" />',
        "unknown attribute",
    ),
    "import_collision": ("import fs\nimport math as fs", "duplicate import"),
    "unicode": ('print "\\u{D800}"', "Unicode"),
    "unsupported_module": ("import gizmo", "module 'gizmo' not found (searched local"),
    "init_unassigned": (
        "class C\nint x\nconstructor()\nend\nend",
        "the constructor must assign required field 'x'",
    ),
}
TRAPS = {
    "overflow": ("int n = 9223372036854775807\nprint n + 1", "overflow"),
    "underflow": ("int n = -9223372036854775808\nprint n - 1", "overflow"),
    "division": ("int n = 0\nprint 5 // n", "division by zero"),
    "division_overflow": ("int n = -9223372036854775808\nprint n // -1", "overflow"),
    "narrow_cast": ("int n = 256\nprint u8(n)", "cast out of range"),
    "signed_cast": ("int n = -1\nprint u64(n)", "cast out of range"),
    "bounds": ("var a = [1]\nprint a[1]", "bounds"),
    "assertion": ('import testing\ntesting.assert(false, "no")', "assertion failed"),
}

NEGATIVE.update(
    {
        "component_type": (
            'import html.*\ncomponent C = <p>{attr v}</p>\nvar a = <C v={1} />\nvar b = <C v="two" />',
            "inconsistent component",
        ),
        "exceptions": ("try\nend", "try requires catch or finally"),
    }
)
TRAPS.update(
    {
        "float_cast": ("double d = 1e100\nprint float(d)", "cast out of range"),
        "json_missing": (
            'import json\nprint json.as_int(json.get(json.parse("{{}}"), "x"))',
            "missing JSON field",
        ),
        "json_invalid": ('import json\nvar j = json.parse("[1,]")', "invalid JSON"),
    }
)


TRAPS.update(
    {
        "invalid_int_string": ('print int("12x")', "integer string"),
        "string_overflow": ('print int("9223372036854775808")', "integer string"),
    }
)


NEGATIVE.update(
    {
        "tuple_dynamic_index": (
            '[int,string] pair=[1,"x"]\nint i=0\nprint pair[i]',
            "tuple indices must be compile-time",
        ),
        "tuple_length": ("[int,string] pair=[1]", "tuple length"),
        "map_bad_key": ("map<double,int> m={}", "map keys"),
        "array_wrong_push": ('int[] a=[]\na.push("x")', "cannot convert"),
        "result_context": ("var r=Result.ok(1)", "expected Result"),
        "catch_after_all": (
            "try\nthrow 1\ncatch Error e\ncatch int i\nend",
            "catch-all must be the last",
        ),
    }
)

POSITIVE.update(
    {
        "parameters_without_parentheses": (
            "function add int a, int b, int c returns int\nreturn a+b+c\nend\n"
            "function value int n = 1 returns int\nreturn n\nend\n"
            "function greet string name\nprint \"hi {name}\"\nend\n"
            "class Box\n    int v = 0\n    function plus int n returns int\n        return this.v + n\n    end\nend\n"
            "print add(1, 2, 3)\nprint value()\nprint value(4)\ngreet \"bo\"\nprint Box(5).plus(2)",
            "6\n1\n4\nhi bo\n7\n",
        ),
    }
)

POSITIVE.update(
    {
        "qualified_html_tags": (
            'import html\nimport svg as s\nprint <html.div class="x"><html.h1>T</html.h1><html.br><html.p>a</html.p></html.div>\n'
            'print <s.svg><s.circle r="1" /></s.svg>',
            '<div class="x"><h1>T</h1><br><p>a</p></div>\n<svg><circle r="1"></circle></svg>\n',
        ),
        "lowercase_library_types": (
            "import random\nimport vecmath.*\nimport args\nvar g = random.generator(3)\nvar old = random.Generator(3)\n"
            "print g.random() == old.random(), mat4() == Mat4(), quat().angle()\n"
            'var p = args.parser("t")\np.flag("v", "v", "verbose")\nprint p.parse(["-v"]).flag("v")',
            "true true 0\ntrue\n",
        ),
        "byte_helpers": (
            'import encoding\nvar d = "h\\u{E9}llo"\nprint encoding.byte_length(d), d.length, encoding.byte_at(d, 1), encoding.byte_slice(d, 3)\n'
            'print encoding.xor(encoding.xor(d, "k1"), "k1") == d, encoding.hex_encode(encoding.byte(255))',
            "6 5 195 llo\ntrue ff\n",
        ),
        "library_cli": (
            'import cli\nvar app = cli.app("notes", "Keeps notes.", "1.0")\napp.flag("verbose", "v", "more")\n'
            'var add = app.command("add", "add one")\nadd.option("tag", "t", "a tag", "misc")\nadd.positional("text", "the note")\n'
            'var r = app.parse(["add", "-v", "--tag=work", "hi"])\nprint r.command, r.flag("verbose"), r.get("tag"), r.get("text")\n'
            'try\n    app.parse_or_throw(["add", "--tagg", "x"])\ncatch cli.usage_error e\n    print e.message\nend\n'
            'print add.usage()',
            "add true work hi\nunknown option --tagg (did you mean --tag?)\nusage: notes add [options] TEXT\n",
        ),
        "library_xml_markdown_ansi": (
            'import xml\nimport markdown\nimport ansi\n'
            'var doc = xml.parse("<a x=\\"1\\"><b>t &amp; u</b><!-- c --><b><![CDATA[<r>]]></b></a>")\n'
            'print doc.get("x"), doc.all("b").length, doc.child("b").text(), doc\n'
            'print markdown.render("# T\\n\\n*a* `b` [c](d)\\n\\n- x\\n- y")\n'
            'ansi.set_enabled(true)\nprint ansi.strip(ansi.bold(ansi.red("z"))), ansi.width(ansi.green("abc"))',
            '1 2 t & u <a x="1"><b>t &amp; u</b><b>&lt;r&gt;</b></a>\n<h1>T</h1>\n<p><em>a</em> <code>b</code> <a href="d">c</a></p>\n<ul>\n<li>x</li>\n<li>y</li>\n</ul>\n\nz 3\n',
        ),
    }
)

if sys.platform.startswith("linux"):
    POSITIVE["ffi_libc_libm"] = (
        'import ffi\nvar libm = ffi.open("m")\nprint ffi.call(ffi.symbol(libm, "cos"), "double(double)", 0.0)\n'
        'print ffi.call(ffi.symbol(libm, "pow"), "double", 2.0, 10.0), ffi.call(ffi.symbol(libm, "sqrtf"), "float(float x)", 4.0)\n'
        'var libc = ffi.open("")\nprint ffi.call(ffi.symbol(libc, "strlen"), "size_t(const char *s)", "h\\u{E9}llo"), ffi.call(ffi.symbol(libc, "abs"), "int32(int32)", -7)',
        "1\n1024 2\n6 7\n",
    )

NEGATIVE.update(
    {
        "parameter_name_missing": (
            "function add int a, int returns int\nreturn a\nend",
            "expected a parameter name",
        ),
    }
)

NEGATIVE.update(
    {
        "map_repetition": (
            "map<string,int> m={}\nprint m*2",
            "maps cannot be repeated",
        ),
        "range_float": ("print 1.0..2.0", "range endpoints must be integers"),
        "hetero_dynamic_repeat": (
            'var pair=[1,"a"]\nint count=2\nprint pair*count',
            "constant count",
        ),
        "dom_no_root": (
            'import html\nprint html.query("p")',
            "requires an element or fragment",
        ),
    }
)

NEGATIVE.update(
    {
        "input_type": ("input(42)", "cannot convert"),
        "input_arity": ('input("a", "b")', "expects zero or one"),
        "command_type": ("import os\nos.command([1, 2])", "cannot convert"),
        "command_scalar": (
            'import os\nos.command("echo hi")',
            "expects an array of strings",
        ),
        "shell_type": ('import os\nos.shell(["echo"])', "cannot convert"),
    }
)

NEGATIVE.update(
    {
        "desktop_constructor_arity": (
            'import desktop\ndesktop.window("Title",1,2,3)',
            "expects optional title",
        ),
        "desktop_constructor_title": (
            "import desktop\ndesktop.window(42)",
            "cannot convert",
        ),
        "desktop_constructor_size": (
            'import desktop\ndesktop.window("Title",1.5)',
            "explicit checked cast",
        ),
        "desktop_load_type": (
            'import desktop\nvar window=desktop.window()\nwindow.load("html")',
            "expects an element or fragment",
        ),
        "desktop_load_arity": (
            "import desktop\nvar window=desktop.window()\nwindow.load()",
            "expects one element or fragment",
        ),
        "desktop_run_arity": (
            "import desktop\nvar window=desktop.window()\nwindow.run(1)",
            "expects no arguments",
        ),
        "desktop_unknown_method": (
            "import desktop\nvar window=desktop.window()\nwindow.unknown()",
            "unknown desktop.window method",
        ),
    }
)

NEGATIVE.update(
    {
        "grouped_constructor_instance": (
            "import desktop\ndesktop.window value=(desktop.window)",
            "is a class reference, not an instance",
        ),
        "constructor_reference_method": (
            "import desktop\nvar Window=(desktop.window)\nWindow.run()",
            "has no instance methods",
        ),

        "constructor_reference_cast": (
            "import desktop\nprint int((desktop.window))",
            "unsupported cast source",
        ),
        "bare_constructor_missing_required": (
            "class Person\nstring name\nend\nvar person=Person()",
            "missing required constructor field",
        ),
        "class_reference_statement": (
            "import desktop\ndesktop.window",
            "is a class reference; call it with ()",
        ),
        "class_reference_field": (
            "class Person\nstring name=\"x\"\nend\nvar person=Person\nprint person.name",
            "is a class reference, not an instance",
        ),
        "desktop_member_diagnostic": (
            "import desktop\nvar value=desktop.windows",
            "module 'desktop' has no member 'windows'",
        ),
    }
)

NEGATIVE.update(
    {
        "generic_inference": (
            "function first<T>(T[] items) returns T\nreturn items[0]\nend\nint[] none = []\nprint first()",
            "cannot infer type parameter T",
        ),
        "generic_arity": ("class Box<T>\nT value\nend\nBox<int, int> b = Box(1)", "expects 1 type argument"),
        "constructor_signature": (
            "class P\nstring name\nend\nfunction(int) returns P make = P",
            "constructor P does not match type",
        ),
        "closure_arity": (
            "var f = function(int x) => x\nprint f(1, 2)",
            "expects 1 argument",
        ),
        "closure_argument_type": (
            'var f = function(int x) => x\nprint f("a")',
            "cannot convert string to int",
        ),
        "function_value_mismatch": (
            "function g(int a, int b) returns int\nreturn a\nend\nfunction(int) returns int f = g",
            "does not match type function(int) returns int",
        ),
        "not_callable": ("var n = 5\nprint n(1)", "is not callable"),
        "weak_primitive": ("weak<int> w = 1", "weak<T> requires a non-null reference type"),
        "which_not_sequence": ("print 5 which > 3", "'which' filters an array, tuple, or set"),
        "which_no_condition": ("var xs = [1]\nprint xs which", "'which' expects a condition"),
        "which_condition_type": ("var xs = [1]\nprint xs which .length", "has no"),
        "filter_predicate": (
            "print [1, 2].filter(function(int x) => x)",
            "cannot convert int to bool",
        ),
        "lambda_default": ("var f = function(int x = 1) => x", "cannot have defaults"),
        "lambda_all_paths": (
            "var f = function(int x)\nif x > 0 do\nreturn 1\nend\nend",
            "must return on all paths",
        ),
        "weak_methods": (
            "class A\nint x = 0\nend\nweak<A> w = A()\nw.reset()",
            "weak references support get() and alive()",
        ),
        "web_handler_signature": (
            'import web\nweb.serve("/", function(int x) => "a", 0)',
            "HTTP handler must take no arguments or one web.request",
        ),
    }
)

MODULE_CASES = [
    (
        "module_override_reads_global",
        {
            "main.fw": "import sub.*\nimport base.*\nBase b = Sub()\nb.hook()\nb.hook()",
            "base.fw": "class Base\n    function hook()\n        print 0\n    end\nend",
            "state.fw": "class Holder\n    int n = 0\nend\nvar holder = Holder()\nfunction bump()\n    holder.n += 1\n    print holder.n\nend",
            "sub.fw": "import state.*\nimport base.*\nclass Sub extends Base\n    function hook()\n        bump()\n    end\nend",
        },
        "1\n2\n",
    ),
    (
        "module_lambdas",
        {
            "main.fw": "import tools\nprint tools.scaled([1, 2, 3])\nvar f = tools.adder(5)\nprint f(1)",
            "tools.fw": "private int factor = 3\npublic function scaled(int[] items) returns int[]\nreturn items.map(function(int x) => x * factor)\nend\npublic function adder(int n) returns function(int) returns int\nreturn function(int x) => x + n\nend",
        },
        "[3, 6, 9]\n6\n",
    ),
    (
        "local_alias",
        {
            "main.fw": "import helpers as h\nprint h.add(2,3)\nprint h.label",
            "helpers.fw": 'public const string label="module"\nprivate function secret() returns int\nreturn 3\nend\npublic function add(int a,int b) returns int\nreturn a+b+secret()\nend',
        },
        "8\nmodule\n",
    ),
    (
        "wildcard",
        {
            "main.fw": 'import utils.*\nprint twice(4)\nvar person=Person("Danny")\nprint person.name',
            "utils.fly": "class Person\nstring name\nend\nfunction twice(int n) returns int\nreturn n*2\nend",
        },
        "8\nDanny\n",
    ),
    (
        "diamond",
        {
            "main.fw": "import left\nimport right\nprint left.value()+right.value()",
            "left.fw": "import shared\nfunction value() returns int\nreturn shared.number\nend",
            "right.fw": "import shared\nfunction value() returns int\nreturn shared.number\nend",
            "shared.fw": 'print "once"\nint number=4',
        },
        "once\n8\n",
    ),
    (
        "components",
        {
            "main.fw": "import widgets as ui\nimport html.*\nprint <ui.Title>Hi</ui.Title>",
            "widgets.fw": "import html.*\ncomponent Title=<h1>{attr inner}</h1>",
        },
        "<h1>Hi</h1>\n",
    ),
    (
        "local_first",
        {
            "main.fw": "import math\nprint math.answer()",
            "math.fw": "function answer() returns int\nreturn 42\nend",
        },
        "42\n",
    ),
    (
        "dotted",
        {
            "main.fw": "import pkg.util as u\nprint u.answer()",
            "pkg/util.fw": "import sibling\nfunction answer() returns int\nreturn sibling.value\nend",
            "pkg/sibling.fly": "int value=9",
        },
        "9\n",
    ),
    (
        "module_exception",
        {
            "main.fw": "import service\ntry\nservice.fail()\ncatch service.Problem e\nprint e.message\nend",
            "service.fw": 'class Problem\nstring message\nend\nfunction fail() returns void\nthrow Problem("module error")\nend',
        },
        "module error\n",
    ),
]

MODULE_CASES.extend(
    [
        (
            "import_order",
            {
                "main.fw": 'import z\nimport a\nprint "main"',
                "z.fw": 'print "z"',
                "a.fw": 'print "a"',
            },
            "z\na\nmain\n",
        ),
        (
            "module_state",
            {
                "main.fw": 'import state as a\nimport state as b\na.count+=1\nprint b.count\nprint a.Counter("x").name',
                "state.fw": "int count=0\nclass Counter\nstring name\nend",
            },
            "1\nx\n",
        ),
    ]
)

MODULE_CASES.extend(
    [
        (
            "zero_parameter_import",
            {
                "main.fw": "import helper\nprint helper.answer()",
                "helper.fw": "private function value returns int\nreturn 42\nend\npublic function answer returns int\nreturn value()\nend",
            },
            "42\n",
        )
    ]
)

MODULE_CASES.extend(
    [
        (
            "generic_collection_class",
            {
                "main.fw": 'import users\narray<users.User> list=array<users.User>([users.User("A")])\nprint string(list)\nprint list[0].name',
                "users.fw": "class User\nstring name\nend",
            },
            '[User(name="A")]\nA\n',
        )
    ]
)

MODULE_ERRORS = [
    (
        "private",
        {
            "main.fw": "import secrets\nprint secrets.value",
            "secrets.fw": "private int value=1",
        },
        "is private",
    ),
    (
        "cycle",
        {"main.fw": "import a", "a.fw": "import b", "b.fw": "import a"},
        "import cycle:",
    ),
    (
        "collision",
        {
            "main.fw": "import a.*\nimport b.*",
            "a.fw": "int value=1",
            "b.fw": "int value=2",
        },
        "wildcard import collision",
    ),
    (
        "unknown_export",
        {"main.fw": "import a\nprint a.nope", "a.fw": "int value=1"},
        "no exported name",
    ),
    (
        "html_scope",
        {"main.fw": "import html.*\nimport a", "a.fw": "var x=<p>no import</p>"},
        "unknown tag",
    ),
    (
        "module_diagnostic",
        {
            "main.fw": "import broken",
            "broken.fw": 'function value() returns int\nreturn "bad"\nend',
        },
        "broken.fw:2:",
    ),
]


MODULE_CASES.append(
    (
        "constructor_references",
        {
            "factories.fw": """import desktop as gui
public const Window=(gui.window)
class Person
    string name="module default"
end
public const PersonClass=(Person)
""",
            "main.fw": """import factories as factory
var window=factory.Window()
print window
var constructor=factory.Window
print constructor("Module window")
var person=factory.Person()
print person.name
var person_constructor=factory.PersonClass
print person_constructor("Named").name
""",
        },
        'desktop.window("Flywheel")\ndesktop.window("Module window")\nmodule default\nNamed\n',
    )
)


POSITIVE.update(
    {
        "outer_call_grouped_operand": (
            "print (1+2)*3\nprint (1, 2)\nprint (2)\nprint (1+2) * 3, 4\nvar x = 5\nprint (x - 1) * (x + 1)\nprint (1 == 1) and true",
            "9\n1 2\n2\n9 4\n24\ntrue\n",
        ),
        "integer_division_any_numeric": (
            "print 7 // 2\nprint -7 // 2\nprint 7.5 // 2.0\nprint -7.9 // 2\nprint typeof(7.5 // 2)\nvar x = 10\nx //= 3\nprint x",
            "3\n-3\n3\n-3\nint\n3\n",
        ),
        "unicode_string_length": (
            'print "héllo".length\nprint len("日本語")\nvar größe = 3\nprint größe',
            "5\n3\n3\n",
        ),
        "unsigned_literals": (
            "u64 big = 18446744073709551615\nprint big\nprint typeof(9223372036854775808)",
            "18446744073709551615\nu64\n",
        ),
        "line_continuation_and_chains": (
            "var total = 1 +\n    2 +\n    3\nvar other = 4 \\\n    + 5\nprint total, other\nprint 1 < 2 < 3, 3 > 2 > 2, 1 <= 1 < 2\nfunction side(int n) returns int\n    print \"eval\"\n    return n\nend\nprint 5 < side(1) < 9",
            "6 9\ntrue false true\neval\nfalse\n",
        ),
        "chars_and_string_methods": (
            """var s = "  Héllo, Wörld  "
print s.trim().upper()
print s.trim().lower()
print "a,b,,c".split(",")
print "one  two\\tthree".split()
print ", ".join(["x", "y"]), ["p", "q"].join("+")
print "banana".replace("an", "AN")
print "banana".find("na"), "banana".find_last("na"), "banana".count("a"), "héllo".find("l")
print "hello".starts_with("he"), "hello".ends_with("lo"), "hello".contains("ell")
print "héllo"[1], "héllo"[1..3], "héllo"[1..<3], "héllo".slice(-3)
print "abc".reverse(), "7".pad_start(3, "0"), "a\\nb\\r\\nc".lines()
char c = 'é'
print c, int(c), char(65), 'a' < 'b', 'x' in "xyz", "ab" + 'c'
print "héllo".chars()
for ch in "añ" do
    print ch
end""",
            'HÉLLO, WÖRLD\nhéllo, wörld\n["a", "b", "", "c"]\n["one", "two", "three"]\nx, y p+q\nbANANa\n2 4 3 2\ntrue true true\né éll él llo\ncba 007 ["a", "b", "c"]\né 233 A true true abc\n[\'h\', \'é\', \'l\', \'l\', \'o\']\na\nñ\n',
        ),
        "array_tools": (
            """int[] xs = [5, 3, 9, 1]
xs.sort()
print xs
xs.sort(function(int a, int b) => a > b)
print xs
xs.reverse()
print xs, xs.slice(1, 3), xs[0..1], xs.index_of(9), xs.contains(4)
xs.insert(0, 42)
print xs, xs.remove_at(0), xs.remove(9), xs
xs.extend([7, 8])
print xs.join("-"), xs.copy()
string[] names = ["bob", "Al", "carl"]
names.sort()
print names""",
            '[1, 3, 5, 9]\n[9, 5, 3, 1]\n[1, 3, 5, 9] [3, 5] [1, 3] 3 false\n[1, 3, 5] 42 true [1, 3, 5]\n1-3-5-7-8 [1, 3, 5, 7, 8]\n["Al", "bob", "carl"]\n',
        ),
        "math_tools": (
            """import math
print math.abs(-5), math.abs(-2.5), math.min(3, 1, 2), math.max(1.5, 2.5), math.clamp(15, 0, 10)
print math.floor(2.7), math.ceil(2.1), math.round(2.5), math.log(math.E), math.log(8, 2)
print math.is_nan(math.NAN), math.is_finite(math.INF), math.tan(0.0), math.atan2(0.0, 1.0)
math.seed(42)
var r = math.random_int(1, 6)
print 1 <= r <= 6, math.random() < 1.0""",
            "5 2.5 1 2.5 10\n2 3 3 1 3\ntrue false 0 0\ntrue true\n",
        ),
        "nullable_primitives": (
            """int? a = null
int? b = 5
print a, b, a otherwise 10, b otherwise 10
print a == null, b == 5, b != 5, a == b
if b != null do
    print b + 1
end
if a != null and a > 0 do
    print "no"
else do
    print "a missing"
end
function first_even(int[] xs) returns int?
    for x in xs do
        if x % 2 == 0 do
            return x
        end
    end
    return null
end
print first_even([1, 3, 4]), first_even([1])
function describe(int? n) returns string
    if n == null do
        return "nothing"
    end
    return "got " + string(n * 2)
end
print describe(null), describe(4)
bool? flag = true
double? d = 2.5
print flag otherwise false, d
map<string, int?> m = {"x": 1, "y": null}
print m, int(b), string(a)
class Opt
    int? value = null
end
var o = Opt()
print o.value otherwise -1
o.value = 3
print o""",
            'null 5 10 5\ntrue true false false\n6\na missing\n4 null\nnothing got 8\ntrue 2.5\n{"x": 1, "y": null} 5 null\n-1\nOpt(value=3)\n',
        ),
        "classes_interfaces_enums_match": (
            """enum Color
    Red, Green
    Blue
end
interface Shape
    function area() returns double
    function label() returns string
end
class Base implements Shape
    string tag = "base"
    function area() returns double
        return 0.0
    end
    function label() returns string
        return "{this.tag}:{this.area()}"
    end
end
class Circle extends Base
    double r
    constructor(double r)
        this.r = r
        this.tag = "circle"
    end
    function area() returns double
        return 3.0 * this.r * this.r
    end
end
class Square extends Base
    double side
    function label() returns string
        return "square " + super.label()
    end
    function area() returns double
        return this.side * this.side
    end
end
var c = Color.Green
print c, c.value, c.name, Color.values(), Color.from_name("Blue"), Color.from_name("Pink")
match c
    case Color.Red do
        print "red"
    case Green, Blue do
        print "cool"
end
Shape[] shapes = [Circle(1.0), Square("sq", 2.0), Base()]
for s in shapes do
    print s.label()
end
Base b = Circle(2.0)
print b.area(), b is Circle, b is Square, (b as Circle).r
Circle? none = b as Circle?
print none != null
if b is Circle do
    print "radius", b.r
end
function describe(Shape shape) returns string
    match shape
        case Circle k if k.r > 1.5 do
            return "big circle"
        case Circle k do
            return "circle"
        case Square sq do
            return "square {sq.side}"
        case Base do
            return "base"
    end
end
for s in shapes do
    print describe(s)
end
print describe(b)
for n in [0, 3, 7, 9] do
    match n
        case 0 do
            print "zero"
        case 1..5 do
            print "small"
        case 6, 7 do
            print "six or seven"
        else do
            print "big"
    end
end
Result<int, string> res = Result.ok(3)
match res
    case ok v do
        print "ok", v
    case error e do
        print "error", e
end
map<Color, int> counts = {Color.Red: 1}
counts[Color.Blue] = 2
print counts
int? maybe = 4
match maybe
    case null do
        print "none"
    case int v do
        print "value", v
end""",
            "Green 1 Green [Red, Green, Blue] Blue null\ncool\ncircle:3\nsquare sq:4\nbase:0\n12 true false 2\ntrue\nradius 2\ncircle\nsquare 2\nbase\nbig circle\nzero\nsmall\nsix or seven\nbig\nok 3\n{Red: 1, Blue: 2}\nvalue 4\n",
        ),
    }
)

POSITIVE.update(
    {
        # Overriding methods with inferred return types are inferred after the top-level body,
        # so their bodies (and functions they call) can read module globals.
        "override_reads_global": (
            "int[] counter = [0]\nfunction bump()\n    counter[0] += 1\n    print counter[0]\nend\n"
            "class Base\n    function hook()\n        print \"base\"\n    end\nend\n"
            "class Sub extends Base\n    function hook()\n        bump()\n    end\nend\n"
            "interface Shape\n    function area() returns int\nend\n"
            "class Sq implements Shape\n    function area()\n        return counter[0] * 10\n    end\nend\n"
            "Base b = Sub()\nb.hook()\nb.hook()\nShape s = Sq()\nprint s.area()\nBase().hook()\n",
            "1\n2\n20\nbase\n",
        ),
    }
)

NEGATIVE.update(
    {
        "missing_interface_method": (
            "interface S\n    function f() returns int\nend\nclass A implements S\n    int x = 0\nend",
            "class A must implement S.f",
        ),
        "override_signature": (
            'class A\n    function f() returns int\n        return 1\n    end\nend\nclass B extends A\n    function f() returns string\n        return "x"\n    end\nend',
            "overrides A.f with a different signature",
        ),
        "override_inferred_signature": (
            'class A\n    function f()\n        return 1\n    end\nend\nclass B extends A\n    function f()\n        return "x"\n    end\nend\nprint 1',
            "overrides A.f with a different signature",
        ),
        "override_inferred_signature_dispatch": (
            'class A\n    function f()\n        return 1\n    end\nend\nclass B extends A\n    function f()\n        return "x"\n    end\nend\nA a = B()\nprint a.f()',
            "overrides A.f with a different signature",
        ),
        "interface_inferred_signature_dispatch": (
            'interface S\n    function f() returns int\nend\nclass A implements S\n    function f()\n        return "x"\n    end\nend\nS s = A()\nprint s.f()',
            "A.f does not match the signature of S.f",
        ),
        "match_exhaustive": (
            "enum E\n    X, Y\nend\nvar e = E.X\nmatch e\n    case E.X do\n        print 1\nend",
            "match is not exhaustive (missing Y)",
        ),
        "init_reads_inst": (
            "class A\n    int x\n    constructor()\n        print this.x\n        this.x = 1\n    end\nend",
            "the constructor uses 'this' before assigning required field 'x'",
        ),
        "init_early_return": (
            "class A\n    int x\n    constructor(bool b)\n        if b do\n            return\n        end\n        this.x = 1\n    end\nend",
            "the constructor can return before assigning required field 'x'",
        ),
        "interface_construct": (
            "interface S\n    function f() returns int\nend\nvar s = S()",
            "interface S cannot be constructed",
        ),
        "inheritance_cycle": ("class A extends A\n    int x = 1\nend", "inheritance cycle"),
        "unrelated_cast": (
            "class A\n    int x = 1\nend\nclass B\n    int y = 1\nend\nvar a = A()\nvar b = a as B",
            "cannot cast A to unrelated type B",
        ),
        "nullable_arithmetic": ("int? a = 1\nprint a + 1", "requires non-null operands"),
        "nullable_implicit": ("int? a = 1\nint b = a", "cannot implicitly convert int? to int"),
        "char_literal_length": ("print 'ab'", "exactly one character"),
        "string_immutable": ('var s = "abc"\ns[0] = \'x\'', "strings are immutable"),
    }
)
TRAPS.update(
    {
        "nullable_cast": ("int? a = null\nprint int(a)", "cannot cast null"),
        "real_division_zero": ("double z = 0.0\nprint 1.0 // z", "division by zero"),
        "narrowed_global_changed": (
            "class A\n    int x = 1\nend\nclass B extends A\n    int y = 2\nend\nA a = B()\nfunction reset() returns void\n    a = A()\nend\nif a is B do\n    reset()\n    print a.y\nend",
            "no longer B",
        ),
    }
)


POSITIVE.update(
    {
        "first_class_methods_and_constructors": (
            """import desktop
class Counter
    int value = 0
    function add(int n) returns int
        this.value += n
        return this.value
    end
    function adder() returns function(int) returns int
        return this.add
    end
end
class Person
    string name
    int age = 0
end
var c = Counter()
var add = c.add
print add(2), add(3), c.value
print c.adder()(10), [1, 2, 3].map(c.add)
function(string) returns Person make = Person
function(string, int) returns Person full = Person
print make("Ann").name, full("Bo", 4)
var makers = [Person, Person]
print makers[0]("Cy", 1)
function(string) returns desktop.window win = desktop.window
var windows = [desktop.window]
print win("from function"), windows[0]("x", 10, 10)""",
            '2 5 5\n15 [16, 18, 21]\nAnn Person(name="Bo", age=4)\nPerson(name="Cy", age=1)\ndesktop.window("from function") desktop.window("x")\n',
        ),
        "mutable_captures": (
            """import testing
var base = testing.live_objects()
function counter() returns function() returns int
    int count = 0
    return function() returns int
        count += 1
        return count
    end
end
function local_effects() returns void
    var next = counter()
    print next(), next(), next()
    int total = 0
    string log = ""
    [1, 2, 3].each(function(int x)
        total += x
        log = log + string(x)
    end)
    print total, log
    var later = function() => total * 10
    total = 7
    print later()
    var fns = [function() => 0]
    fns.clear()
    for i in [1, 2] do
        fns.push(function() => i * 100)
    end
    print fns[0](), fns[1]()
    int depth = 0
    var outer = function()
        var inner = function()
            depth += 5
        end
        inner()
        inner()
    end
    outer()
    print depth
end
local_effects()
print testing.live_objects() == base""",
            "1 2 3\n6 123\n70\n100 200\n10\ntrue\n",
        ),
        "generics": (
            """class Box<T>
    T value
    function get() returns T
        return this.value
    end
    function with(T other) returns Box<T>
        return Box<T>(other)
    end
end
class Pair<A, B>
    A first
    B second
    function swap() returns Pair<B, A>
        return Pair(this.second, this.first)
    end
end
class Stack<T>
    T[] items
    constructor()
        this.items = []
    end
    function push(T item)
        this.items.push(item)
    end
    function pop() returns T?
        if this.items.length == 0 do
            return null
        end
        return this.items.pop()
    end
end
function first<T>(T[] items) returns T
    return items[0]
end
function map_all<T, U>(T[] items, function(T) returns U f) returns U[]
    U[] out = []
    for item in items do
        out.push(f(item))
    end
    return out
end
var b = Box(5)
print b.get(), typeof(b), Box<string>("hi").with("there").get()
print first([3, 4]), first(["a"]), first<double>([1.5])
print map_all([1, 2, 3], function(int x) => "n{x}")
var p = Pair("one", 1)
print p.swap(), typeof(p.swap())
Stack<int> st = Stack()
st.push(1)
st.push(2)
print st.pop(), st.pop(), st.pop()
Box<int>[] boxes = [Box(1), Box(2)]
print boxes.map(function(Box<int> x) => x.get() * 10)
var getter = first<int>
print getter([9])""",
            '5 Box<int> there\n3 a 1.5\n["n1", "n2", "n3"]\nPair<int,string>(first=1, second="one") Pair<int,string>\n2 1 null\n[10, 20]\n9\n',
        ),
    }
)

POSITIVE.update({"sets_hashing_iterators": ('import testing\nvar base = testing.live_objects()\nclass Point\n    int x\n    int y\n    function equals(Point other) returns bool\n        return this.x == other.x and this.y == other.y\n    end\n    function hash() returns int\n        return this.x * 31 + this.y\n    end\nend\nclass Countdown\n    int n\n    function next() returns int?\n        if this.n == 0 do\n            return null\n        end\n        this.n -= 1\n        return this.n + 1\n    end\nend\nclass Range\n    int stop\n    function iterator() returns Countdown\n        return Countdown(this.stop)\n    end\nend\nfunction check() returns void\n    set<int> s = {3, 1, 3, 2}\n    print s, s.length, 2 in s, 5 in s\n    s.add(5)\n    print s.remove(1), s.remove(9), s\n    var words = set(["a", "b", "a"])\n    print words, words.contains("b")\n    set<string> empty = {}\n    print empty.length\n    var other = set([2, 9])\n    print s.union(other), s.intersection(other), s.difference(other), set([2]).is_subset(s)\n    for x in s do\n        print "item", x\n    end\n    print Point(1, 2) == Point(1, 2), Point(1, 2) != Point(2, 1)\n    map<Point, string> names = {Point(1, 2): "a"}\n    names[Point(1, 2)] = "b"\n    names[Point(3, 4)] = "c"\n    print names.length, names[Point(1, 2)], Point(3, 4) in names, Point(9, 9) in names\n    print names.remove(Point(3, 4)), names.length\n    set<Point> points = {Point(0, 0), Point(0, 0)}\n    print points.length\n    map<[int, string], int> pairs = {}\n    pairs[[1, "a"]] = 10\n    pairs[[1, "a"]] += 1\n    print pairs, [1, "a"] in pairs, [1, "b"] in pairs\n    set<[int, int]> grid = {[0, 0], [0, 1], [0, 0]}\n    print grid.length\n    for n in Countdown(3) do\n        print "count", n\n    end\n    for n in Range(2) do\n        print "range", n\n    end\n    map<string, int> ages = {"ann": 3, "bo": 4}\n    for name, age in ages do\n        print name, age\n    end\n    for i, w in ["x", "y"] do\n        print i, w\n    end\n    print ages.values()\nend\ncheck()\nprint testing.live_objects() == base\n', '{3, 1, 2} 3 true false\ntrue false {3, 2, 5}\n{"a", "b"} true\n0\n{3, 2, 5, 9} {2} {3, 5} true\nitem 3\nitem 2\nitem 5\ntrue true\n2 b true false\ntrue 1\n1\n{(1, "a"): 11} true false\n2\ncount 3\ncount 2\ncount 1\nrange 2\nrange 1\nann 3\nbo 4\n0 x\n1 y\n[3, 4]\ntrue\n')})
NEGATIVE.update(
    {
        "map_key_without_hash": (
            "class P\n    int x = 0\nend\nmap<P, int> m = {}\nm[P()] = 1",
            "must define hash() returns int and equals",
        ),
        "iterator_not_nullable": (
            "class C\n    function next() returns int\n        return 1\n    end\nend\nfor x in C() do\nend",
            "next() must return a nullable value",
        ),
        "set_pairs": ("set<int> s = {1}\nfor i, x in s do\nend", "sets have no index"),
    }
)

POSITIVE.update(
    {
        "stdlib_fs_time_regex_json_io": ('import os\nimport fs\nimport time\nimport regex\nimport io\nimport json\nenum Role\n    Admin, User\nend\nclass Address\n    string city\n    int? zip = null\nend\nclass Person\n    string name\n    int age = 0\n    Address[] homes = []\n    Role role = Role.User\n    map<string, int> scores = {}\n    string? nickname = null\nend\nfs.mkdir("fsdemo/sub")\nfs.write("fsdemo/a.txt", "one\\n")\nfs.append("fsdemo/a.txt", "two\\n")\nprint fs.read("fsdemo/a.txt").lines(), fs.list("fsdemo"), fs.walk("fsdemo")\nprint fs.is_dir("fsdemo"), fs.is_file("fsdemo/a.txt"), fs.size("fsdemo/a.txt")\nprint fs.join("fsdemo", "sub", "x.json"), fs.basename("a/b.txt"), fs.extension("a/b.txt"), fs.stem("a/b.txt"), fs.dirname("a/b.txt")\nfs.copy("fsdemo/a.txt", "fsdemo/b.txt")\nfs.move("fsdemo/b.txt", "fsdemo/sub/c.txt")\nprint fs.walk("fsdemo")\nprint fs.remove_all("fsdemo"), fs.is_dir("fsdemo")\nprint time.format(0.0), time.format(86400.0 * 365.0, "%Y-%m-%d")\nvar d = time.date(1700000000.0)\nprint d.year, d.month, d.day, d.weekday\nprint time.from_date(2023, 11, 14, 22, 13, 20.0), time.parse("2001-02-03T04:05:06Z")\nprint time.now() > 1700000000.0\nprint regex.matches("[a-z]+", "abc"), regex.contains("\\\\d", "a1"), regex.find("\\\\d+", "ab12c345")\nprint regex.find_all("\\\\d+", "a1b22c333"), regex.groups("(\\\\w+)@(\\\\w+)", "me@host"), regex.groups("x", "y")\nprint regex.replace("(\\\\d+)", "a1b22", "<$1>"), regex.split(",\\\\s*", "a, b,c")\nvar j = json.parse("{{\\"items\\": [1, 2, {{\\"k\\": true}}], \\"name\\": \\"x\\"}}")\nprint j["items"][1], json.length(j["items"]), json.keys(j), j["items"][2]["k"]\nfor item in json.items(j["items"]) do\n    print json.kind(item)\nend\nvar p = Person("Ann", 30, [Address("Oslo", 1234)], Role.Admin, {"math": 9}, null)\nvar text = json.encode(p)\nprint text\nPerson back = json.decode(text)\nprint back\nprint Person.from_json("{{\\"name\\": \\"Bo\\", \\"homes\\": [{{\\"city\\": \\"Rome\\"}}]}}")\nprint json.decode<int[]>("[1, 2, 3]"), json.decode<map<string, double?>>("{{\\"a\\": 1.5, \\"b\\": null}}")\nprint json.encode([1, 2], 2)\nprint json.encode({"k": [true, false]})\nprint json.decode<set<int>>("[3, 3, 1]")\nprint os.args()\nio.write("no newline")\nio.write("\\n")\nvar f = io.open("io-demo.txt", "w")\nf.write("first\\nsecond\\n")\nf.close()\nvar g = io.open("io-demo.txt")\nprint g.read_line(), g.read_line(), g.read_line()\ng.close()\nprint io.open("io-demo.txt").lines()\nfs.remove("io-demo.txt")\n', '["one", "two"] ["a.txt", "sub"] ["a.txt", "sub"]\ntrue true 8\nfsdemo/sub/x.json b.txt .txt b a\n["a.txt", "sub", "sub/c.txt"]\n4 false\n1970-01-01T00:00:00Z 1971-01-01\n2023 11 14 2\n1700000000 981173106\ntrue\ntrue true 12\n["1", "22", "333"] ["me", "host"] null\na<1>b<22> ["a", "b", "c"]\n2 3 ["items", "name"] true\nnumber\nnumber\nobject\n{"name":"Ann","age":30,"homes":[{"city":"Oslo","zip":1234}],"role":"Admin","scores":{"math":9},"nickname":null}\nPerson(name="Ann", age=30, homes=[Address(city="Oslo", zip=1234)], role=Admin, scores={"math": 9}, nickname=null)\nPerson(name="Bo", age=0, homes=[Address(city="Rome", zip=null)], role=User, scores={}, nickname=null)\n[1, 2, 3] {"a": 1.5, "b": null}\n[\n  1,\n  2\n]\n{"k":[true,false]}\n{3, 1}\n[]\nno newline\nfirst second null\n["first", "second"]\n'),
        "stdlib_net": ('import net\nvar server = net.listen("127.0.0.1", 0)\nvar port = server.port()\nvar client = net.connect("localhost", port, 2.0)\nvar peer = server.accept()\nclient.send("hello\\nworld\\n")\nprint peer.receive_line(), peer.receive_line()\npeer.send("pong")\npeer.close()\nprint client.receive(), client.receive() == ""\nprint client.receive_line()\nclient.close()\nserver.close()\nprint net.resolve("localhost").length > 0\nvar v6 = net.listen("::1", 0)\nvar c6 = net.connect("::1", v6.port())\nvar p6 = v6.accept()\nc6.send("six")\nprint p6.receive(3), c6.address().starts_with("[::1]")\ntry\n    c6.close()\n    c6.send("x")\ncatch NetworkError e\n    print e.message\nend\n', 'hello world\npong true\nnull\ntrue\nsix true\nsocket is closed\n'),
    }
)
if os.name != "nt":
    POSITIVE["stdlib_processes"] = ('import os\nvar r = os.run(["sh", "-c", "echo out; echo err >&2; exit 3"])\nprint r.status, r.stdout.trim(), r.stderr.trim(), r.timed_out\nvar pr = os.process(["cat"])\npr.input = "fed through stdin"\nprint pr.run().stdout\nvar slow = os.process(["sleep", "5"])\nslow.timeout = 0.2\nvar sr = slow.run()\nprint sr.timed_out\nvar cw = os.process(["pwd"])\ncw.cwd = "/tmp"\ncw.env["FLY_X"] = "42"\nprint cw.run().stdout.trim()\nvar envp = os.process(["sh", "-c", "echo $FLY_X"])\nenvp.env["FLY_X"] = "42"\nprint envp.run().stdout.trim()\nprint os.pipeline([["printf", "b\\\\na\\\\nc\\\\n"], ["sort"], ["head", "-n", "2"]]).stdout.lines()\n', '3 out err false\nfed through stdin\ntrue\n/tmp\n42\n["a", "b"]\n')
NEGATIVE.update(
    {
        "json_decode_target": ('import json\nprint json.decode("[1]")', "needs a target type"),
        "json_decode_interface": (
            'import json\ninterface S\n    function f() returns int\nend\nS s = json.decode("{{}}")',
            "cannot decode S from JSON",
        ),
    }
)
TRAPS.update(
    {
        "regex_invalid": ('import regex\nprint regex.matches("(", "x")', "RegexError"),
        "json_missing_field": (
            'import json\nclass P\n    string name\nend\nprint P.from_json("{{}}")',
            "missing JSON field 'name'",
        ),
        "net_refused": ('import net\nvar l = net.listen("127.0.0.1", 0)\nvar p = l.port()\nl.close()\nnet.connect("127.0.0.1", p)', "NetworkError"),
    }
)

POSITIVE.update(
    {
        "threads_channels_mutex": ('import thread\nimport gc\nimport testing\nclass Node\n    string name\n    Node? next = null\nend\nfunction work(int n) returns int\n    int total = 0\n    for i in 0..<n do\n        total += i\n    end\n    return total\nend\nfunction check() returns void\n    var base = testing.live_objects()\n    thread.task<int>[] tasks = []\n    for i in 1..4 do\n        tasks.push(thread.spawn(function() => work(i * 1000)))\n    end\n    print tasks.map(function(thread.task<int> t) => t.join())\n    var failing = thread.spawn(function() returns int\n        throw RuntimeError("boom")\n    end)\n    try\n        failing.join()\n    catch RuntimeError e\n        print "caught", e.message\n    end\n    thread.channel<string> ch = thread.channel(2)\n    var producer = thread.spawn(function()\n        for w in ["a", "b", "c", "d"] do\n            ch.send(w)\n        end\n        ch.close()\n    end)\n    string got = ""\n    var item = ch.receive()\n    while item != null do\n        got = got + item\n        item = ch.receive()\n    end\n    producer.join()\n    print got, ch.try_receive()\n    var lock = thread.mutex()\n    int[] counter = [0]\n    thread.task<void>[] adders = []\n    for i in 0..<4 do\n        adders.push(thread.spawn(function()\n            for k in 0..<1000 do\n                lock.lock()\n                counter[0] += 1\n                lock.unlock()\n            end\n        end))\n    end\n    for a in adders do\n        a.join()\n    end\n    print counter[0], thread.cores() >= 1\n    tasks.clear()\n    adders.clear()\n    var a = Node("a")\n    var b = Node("b", a)\n    a.next = b\n    print testing.live_objects() > base\nend\ncheck()\nprint gc.collect() >= 2\nvar x = Node("x")\nx.next = x\n', "[499500, 1999000, 4498500, 7998000]\ncaught boom\nabcd null\n4000 true\ntrue\ntrue\n"),
        "cycle_collection": ('import gc\nimport testing\nimport html.*\nclass Node\n    string name\n    Node? next = null\n    function() returns string callback = function() => "none"\nend\nvar base = testing.live_objects()\nfunction churn() returns void\n    for i in 0..<1000 do\n        var a = Node("a")\n        var b = Node("b", a)\n        a.next = b\n        map<string, Node> registry = {}\n        registry["self"] = a\n        a.callback = function() returns string\n            return registry["self"].name\n        end\n    end\n    var page = <div><p>text</p></div>\n    var keep = Node("keep")\n    print keep.name\nend\nchurn()\nprint testing.live_objects() > base\nvar freed = gc.collect()\nprint freed > 0, testing.live_objects() == base\n', "keep\ntrue\ntrue true\n"),
    }
)
NEGATIVE.update(
    {
        "spawn_arguments": ("import thread\nthread.spawn(function(int x) => x)", "function taking no arguments"),
        "channel_type": ("import thread\nvar c = thread.channel()", "needs an element type"),
    }
)

POSITIVE.update({"html_selectors_families_svg": ('import html.*\nimport svg.*\nelements widgets\n    my-card: title, size\n    my-spacer void: height\n    my-any: *\nend\nvar page = <div id="root">\n    <ul class="list">\n        <li class="item">one</li>\n        <li class="item special">two</li>\n        <li class="item">three</li>\n        <li class="item">four</li>\n    </ul>\n    <p>after</p>\n    <span>x</span>\n    <input type="number" min={0} max={10} step={0.5} disabled={false} />\n    <progress value={3} max={10}></progress>\n    <svg viewBox="0 0 10 10" width={10}><circle cx="5" cy="5" r={4} fill="red" /></svg>\n    <my-card title="Hi" size={3}>content</my-card>\n    <my-spacer height="4" />\n    <my-any whatever="ok" />\n    <button onclick="alert(1)">js</button>\n    <details open={true}><summary>s</summary></details>\n</div>\nprint page.query_all("li:first-child").map(function(element e) => e.text_content)\nprint page.query_all("li:last-child, li:nth-child(2)").map(function(element e) => e.text_content)\nprint page.query_all("li:nth-child(odd)").length, page.query_all("li:nth-child(2n+3)").length, page.query_all("li:nth-last-child(1)")[0].text_content\nprint page.query_all("li:not(.special)").length, page.query_all("ul + p").length, page.query_all("ul ~ span").length, page.query_all("li.special + li")[0].text_content\nprint page.query_all("p:empty").length, page.query_all("li:only-child").length, page.query_all("div > ul > li:first-of-type")[0].text_content\nvar two = page.query(".special")\nif two != null do\n    var parent = two.parent\n    if parent != null do\n        print parent.tag\n    end\n    var next = two.next_sibling\n    if next != null do\n        print next.text_content, two.previous_sibling != null\n    end\n    var root = two.closest("div")\n    if root != null do\n        print root.id\n    end\n    print two.closest("section") == null, two.matches("ul > .special"), two.matches("li + li")\nend\nprint page.query("svg")\nprint page.query("my-card")\nprint page.query("input")\n', '["one"]\n["two", "four"]\n2 1 four\n3 1 1 three\n0 0 one\nul\nthree true\nroot\ntrue true true\n<svg viewBox="0 0 10 10" width="10"><circle cx="5" cy="5" r="4" fill="red"></circle></svg>\n<my-card title="Hi" size="3">content</my-card>\n<input type="number" min="0" max="10" step="0.5">\n')})
NEGATIVE.update(
    {
        "unused_component_tag": (
            "import html.*\ncomponent Broken = <dvi>{attr inner}</dvi>",
            "unknown tag 'dvi'",
        ),
        "unused_component_attribute": (
            'import html.*\ncomponent Broken = <p hrefx="x">{attr inner}</p>',
            "unknown attribute 'hrefx' on <p>",
        ),
        "family_attribute": (
            "elements w\n    my-card: title\nend\nvar x = <my-card size=\"1\" />",
            "unknown attribute 'size' on <my-card>",
        ),
        "event_handler_type": (
            "import html.*\nvar x = <button onclick={function(int n) => print(n)}>b</button>",
            "event attribute 'onclick' expects",
        ),
    }
)
TRAPS["selector_pseudo"] = ('import html.*\nprint <p />.matches("p:hover")', "unsupported pseudo-class")

POSITIVE.update(
    {
        "markup_sequences": (
            'import html.*\nstring[] names = ["a", "<b>"]\nelement? none = null\nprint <ul>{names.map(function(string n) => <li>{n}</li>)}{none}</ul>\nprint <p>{[1, 2]}</p>',
            "<ul><li>a</li><li>&lt;b&gt;</li></ul>\n<p>12</p>\n",
        ),
        "example_types": ('# Classes, interfaces, enums, generics, optional values, and pattern matching.\ninterface Shape\n    function area() returns double\n    function name() returns string\nend\n\nclass Circle implements Shape\n    double radius\n    function area() returns double\n        return 3.14159 * this.radius * this.radius\n    end\n    function name() returns string\n        return "circle"\n    end\nend\n\nclass Rectangle implements Shape\n    double width\n    double height\n    function area() returns double\n        return this.width * this.height\n    end\n    function name() returns string\n        return "rectangle"\n    end\nend\n\nclass Square extends Rectangle\n    constructor(double side)\n        super.constructor(side, side)\n    end\n    function name() returns string\n        return "square"\n    end\nend\n\nenum Verdict\n    Small, Medium, Large\nend\n\nfunction judge(Shape shape) returns Verdict\n    match shape\n        case Square s if s.width > 3.0 do\n            return Verdict.Large\n        case Circle c if c.radius < 1.0 do\n            return Verdict.Small\n        else do\n            return Verdict.Medium\n    end\nend\n\nclass Stack<T>\n    T[] items\n    constructor()\n        this.items = []\n    end\n    function push(T item)\n        this.items.push(item)\n    end\n    function pop() returns T?\n        if this.items.length == 0 do\n            return null\n        end\n        return this.items.pop()\n    end\nend\n\nShape[] shapes = [Circle(0.5), Rectangle(2.0, 3.0), Square(4.0)]\nfor shape in shapes do\n    print shape.name(), shape.area(), judge(shape)\nend\n\nStack<string> names = Stack()\nnames.push("first")\nnames.push("second")\nvar top = names.pop()\nprint top otherwise "empty", names.pop() otherwise "empty", names.pop() otherwise "empty"\n', "circle 0.7853975 Small\nrectangle 6 Medium\nsquare 16 Large\nsecond first empty\n"),
    }
)

# Beta feedback: grouped function types, character-aware regex, stack overflow, self-imports.
POSITIVE.update(
    {
        "function_type_grouping": (
            "(function() returns int)[] fs = []\nfs.push(function() => 7)\nprint fs[0](), fs.length\n"
            "function(int) returns int[] pair = function(int n) => [n, n]\nprint pair(3)\n"
            "(function(int) returns int)? maybe = null\nprint maybe == null\n",
            "7 1\n[3, 3]\ntrue\n",
        ),
        "threads_shared_collections": (
            "import thread\nint[] xs = []\nmap<int, int> m = {}\nthread.task<void>[] ws = []\n"
            "for t in 0..<4 do\n    ws.push(thread.spawn(function()\n        for k in 0..<20000 do\n"
            "            xs.push(k)\n            m[k % 100] = k\n            if k % 2 == 0 do\n"
            "                xs.pop()\n            end\n        end\n    end))\nend\n"
            "for w in ws do\n    w.join()\nend\nprint xs.length, m.length\n",
            "40000 100\n",
        ),
        "regex_characters": (
            'import regex\nprint regex.find(".", "é")\nprint regex.find_all("[^a]", "aéb😀")\n'
            'print regex.replace("é+", "caféé!", "E"), regex.split("ß", "aßbßc")\n'
            'print regex.matches("^.{{3}}$", "日本語"), regex.groups("(.)(.)", "ñü")\n',
            'é\n["é", "b", "😀"]\ncafE! ["a", "b", "c"]\ntrue ["ñ", "ü"]\n',
        ),
    }
)
NEGATIVE.update(
    {
        "function_type_array_hint": (
            "function() returns int[] fs = []",
            "group the function type: (function() returns int)[]",
        ),
        "int_spelling": ('int x = "a"', "cannot convert string to int"),
    }
)
TRAPS.update(
    {
        "stack_overflow": (
            "function f(int n) returns int\n    return f(n + 1) + 1\nend\nprint f(0)",
            "stack overflow",
        ),
        "stack_overflow_thread": (
            "import thread\nfunction f(int n) returns int\n    return f(n + 1) + 1\nend\n"
            "print thread.spawn(function() => f(0)).join()",
            "stack overflow",
        ),
    }
)
MODULE_CASES.extend(
    [
        (
            "native_named_entry",
            {"main.fw": 'import math\nprint "main"', "math.fw": "import math\nprint math.sqrt(4.0)"},
            "2\nmain\n",
        ),
    ]
)
MODULE_ERRORS.append(("self_import", {"main.fw": "import main"}, "module 'main' imports itself"))


# 2.18: `void component` declares a component used like an HTML void element.
POSITIVE.update(
    {
        "void_component": (
            'import html.*\nvoid component Icon = <i class="icon-{attr name}" style={attr style}></i>\ncomponent Card = <div><Icon name="card">{attr inner}</div>\nvar star = <Icon name="star">\nprint star\nprint <p><Icon name="a"> and <Icon name="b" style="x" /></p>\nprint <Card><b>c</b></Card>\nprint <ul>{<li><Icon name="d"></li>}</ul>\npublic void component Rule = <hr>\nprint <Rule>\n',
            '<i class="icon-star" style=""></i>\n<p><i class="icon-a" style=""></i> and <i class="icon-b" style="x"></i></p>\n<div><i class="icon-card" style=""></i><b>c</b></div>\n<ul><li><i class="icon-d" style=""></i></li></ul>\n<hr>\n',
        ),
    }
)
NEGATIVE.update(
    {
        "void_component_inner": (
            "import html.*\nvoid component Icon = <i>{attr inner}</i>",
            "void component Icon has no children",
        ),
        "void_component_children": (
            "import html.*\nvoid component Icon = <i />\nvar x = <p><Icon>text</Icon></p>",
            "mismatched closing tag",
        ),
    }
)
MODULE_CASES.append(
    (
        "void_components",
        {
            "main.fw": 'import html.*\nimport widgets as w\nimport widgets.*\nprint <w.Icon name="a" />\nprint <p><Icon name="b" /></p>',
            "widgets.fw": "import html.*\nvoid component Icon = <i class={attr name} />\nprint <Icon name=\"own\">",
        },
        '<i class="own"></i>\n<i class="a"></i>\n<p><i class="b"></i></p>\n',
    )
)
MODULE_ERRORS.extend(
    [
        (
            "void_component_children",
            {
                "main.fw": "import html.*\nimport widgets as w\nprint <w.Icon>text</w.Icon>",
                "widgets.fw": "import html.*\nvoid component Icon = <i />",
            },
            "void component <Icon> cannot have children",
        ),
        (
            "void_component_unclosed",
            {
                "main.fw": "import html.*\nimport widgets.*\nprint <Icon>",
                "widgets.fw": "import html.*\nvoid component Icon = <i />",
            },
            "a void component declared in another module needs '/>'",
        ),
    ]
)


# 2.3 beta-3: language and library additions.
POSITIVE.update(
    {
        "literal_braces": (
            'import html.*\nvar c = "red"\nvar name = "Ann"\n'
            'print "body { color: {c}; } {{x}}"\n'
            'print "function f() {\n  return {name};\n}"\n'
            'print "{ name }"\n'
            'print <style>p { color: {c}; }</style>\n',
            "body { color: red; } {x}\n"
            "function f() {\n  return Ann;\n}\n"
            "{ name }\n"
            "<style>p { color: red; }</style>\n",
        ),
        "format_specs": (
            'var price = 1234.5\nvar n = 42\n'
            'print "[{price:.2f}] [{n:>6}] [{n:<4}|] [{n:^6}] [{n:05}] [{price:,.1f}] [{1234567:,}]"\n'
            'print "[{255:x}] [{255:#X}] [{5:b}] [{-3:+}] [{0.256:.1%}] [{"hi":*^6}] [{"abcdef":.3}] [{n:.1f}]"\n'
            'try\n    print "{n:q}"\ncatch ValueError e\n    print e.message\nend\n',
            "[1234.50] [    42] [42  |] [  42  ] [00042] [1,234.5] [1,234,567]\n"
            "[ff] [0XFF] [101] [-3] [25.6%] [**hi**] [abc] [42.0]\n"
            "unknown integer format type 'q'\n",
        ),
        "data_enums_and_destructuring": (
            "enum Shape\n    Circle(double radius)\n    Rect(double w, double h)\n    Empty\nend\n"
            "function area(Shape s) returns double\n    match s\n        case Shape.Circle(r) do\n"
            "            return 3.0 * r * r\n        case Shape.Rect(w, h) if w == h do\n"
            "            return w * w\n        case Shape.Rect(w, h) do\n            return w * h\n"
            "        case Shape.Empty do\n            return 0.0\n    end\nend\n"
            "Shape[] shapes = [Shape.Circle(1.0), Shape.Rect(2.0, 3.0), Shape.Rect(2.0, 2.0), Shape.Empty]\n"
            "for s in shapes do\n    print s, area(s)\nend\n"
            "print Shape.Circle(1.0) == Shape.Circle(1.0), Shape.Circle(1.0) != Shape.Circle(2.0), Shape.Empty == Shape.Empty\n"
            "match [Shape.Rect(1.0, 2.0), Shape.Empty]\n    case [Shape.Rect(w, _), Shape.Empty] do\n"
            "        print \"nested\", w\n    else do\n        print \"no\"\nend\n"
            "int[] xs = [1, 2]\nmatch xs\n    case [x, y] do\n        print x + y\n    else do\n        print 0\nend\n"
            "var (name, count) = [\"a\", 3]\nvar [p, _, q] = [1, 2, 3]\nprint name, count, p, q\n"
            "try\n    var [m, k] = [1, 2, 3]\ncatch ValueError e\n    print e.message\nend\n",
            "Shape.Circle(radius=1) 3\nShape.Rect(w=2, h=3) 6\nShape.Rect(w=2, h=2) 4\nShape.Empty 0\n"
            "true true true\nnested 1\n3\na 3 1 3\ncannot destructure 3 element(s) into 2 name(s)\n",
        ),
        "operators_visibility_defer": (
            "class Vec\n    readonly int x\n    readonly int y\n    private int secret = 7\n"
            "    function operator +(Vec o) returns Vec\n        return Vec(this.x + o.x, this.y + o.y)\n    end\n"
            "    function operator -() returns Vec\n        return Vec(-this.x, -this.y)\n    end\n"
            "    function operator ==(Vec o) returns bool\n        return this.x == o.x and this.y == o.y\n    end\n"
            "    function operator <(Vec o) returns bool\n        return this.x < o.x\n    end\n"
            "    function operator [](int i) returns int\n        if i == 0 do\n            return this.x\n        end\n"
            "        return this.y\n    end\n    function to_string returns string\n        return \"<{this.x},{this.y}>\"\n    end\n"
            "    function peek returns int\n        return this.secret\n    end\nend\n"
            "var a = Vec(1, 2)\nvar b = a + Vec(3, 4)\nprint b, -a, a == Vec(1, 2), a != b, a < b, a >= b, b[1], a.peek()\n"
            "function work returns int\n    defer print \"first in, last out\"\n    defer\n        print \"second\"\n    end\n"
            "    print \"body\"\n    return 1\nend\nprint work()\n"
            "var frozen = [3, 1].freeze()\ntry\n    frozen.push(2)\ncatch ValueError e\n    print e.message, frozen.is_frozen()\nend\n"
            'print "b" > "a", "abc" < "abd"\n',
            "<4,6> <-1,-2> true true true false 6 7\nbody\nsecond\nfirst in, last out\n1\n"
            "cannot modify a frozen array true\ntrue true\n",
        ),
        "generic_constraints_and_methods": (
            "interface Named\n    function label returns string\nend\nclass Dog implements Named\n    string name\n"
            "    function label returns string\n        return this.name\n    end\nend\n"
            "function shout<T implements Named>(T item) returns string\n    return item.label().upper()\nend\n"
            "function biggest<T is comparable>(T[] items) returns T\n    var best = items[0]\n    for x in items do\n"
            "        if x > best do\n            best = x\n        end\n    end\n    return best\nend\n"
            "class Box<T>\n    T value\n    function map<U>(function(T) returns U f) returns Box<U>\n"
            "        return Box<U>(f(this.value))\n    end\nend\n"
            "print shout(Dog(\"rex\")), biggest([3, 9, 2]), biggest([\"b\", \"c\", \"a\"])\n"
            "print Box(4).map(function(int x) => \"n{x}\").value\n",
            "REX 9 c\nn4\n",
        ),
        "crypto_encoding_compress": (
            "import crypto\nimport encoding\nimport compress\nimport uuid\n"
            'print crypto.sha256("abc")\nprint crypto.sha1("abc"), crypto.md5("")\n'
            'print crypto.hmac_sha256("key", "The quick brown fox jumps over the lazy dog")\n'
            'print encoding.base64_encode("hello?"), encoding.base64url_encode("hello?"), encoding.base64_decode("aGk=")\n'
            'print encoding.hex_encode("hi"), encoding.url_encode("a b&é"), encoding.form_decode("a+b%21")\n'
            'var text = "abcabcabc-" * 100\nvar z = compress.gzip(text)\n'
            'print z.length < 100, compress.gunzip(z) == text, compress.unzlib(compress.zlib(text, 9)) == text, compress.crc32("123456789")\n'
            'var files = compress.unzip(compress.zip({"a.txt": "alpha", "dir/b.txt": text}))\nprint files["a.txt"], files["dir/b.txt"] == text\n'
            'var id = uuid.v4()\nprint uuid.is_valid(id), id[14], uuid.v7()[14], crypto.random_hex(4).length, crypto.secure_equal("a", "a")\n',
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad\n"
            "a9993e364706816aba3e25717850c26c9cd0d89d d41d8cd98f00b204e9800998ecf8427e\n"
            "f7bc83f430538424b13298e6aa6fb143ef4d59a14946175997479dbc2d1a3cd8\n"
            "aGVsbG8/ aGVsbG8_ hi\n6869 a%20b%26%C3%A9 a b!\ntrue true true 3421780262\nalpha true\ntrue 4 7 8 true\n",
        ),
        "config_formats": (
            "import toml\nimport yaml\nimport json\nimport csv\n"
            'var t = toml.parse("title = \\"x\\"\\n[server]\\nports = [80, 443]\\n[[users]]\\nname = \\"a\\"\\n")\n'
            "print json.stringify(t)\n"
            'var y = yaml.parse("name: demo\\nbase: &b\\n  retries: 3\\nprod:\\n  <<: *b\\n  debug: false\\nitems:\\n  - 1\\n  - two\\ntext: |\\n  line\\n")\n'
            "print json.stringify(y)\n"
            'print csv.parse("a,\\"b,c\\"\\n1,\\"say \\"\\"hi\\"\\"\\"\\n"), csv.format([["x", "y,z"]]).trim()\n',
            '{"server":{"ports":[80,443]},"title":"x","users":[{"name":"a"}]}\n'
            '{"base":{"retries":3},"items":[1,"two"],"name":"demo","prod":{"debug":false,"retries":3},"text":"line\\n"}\n'
            '[["a", "b,c"], ["1", "say \\"hi\\""]] x,"y,z"\n',
        ),
        "library_modules": (
            "import url\nimport bigint\nimport decimal\nimport args\nimport html\n"
            'var u = url.parse("HTTPS://me@Example.com:8443/a/b?x=1&y=two+words#top")\n'
            "print u.host, u.port, u.path, u.params(), url.join(\"http://a/b/c/d;p?q\", \"../g\")\n"
            'var f = bigint.of(1)\nfor n in 1..25 do\n    f = f * bigint.of(n)\nend\nprint f, f // bigint.parse("1000000"), bigint.of(2).pow(70)\n'
            'print decimal.parse("0.1") + decimal.parse("0.2"), decimal.parse("2.675").round(2), decimal.of(1) / decimal.of(8)\n'
            'var cli = args.parser("tool")\ncli.flag("verbose", "v", "more")\ncli.option("width", "w", "w", "80")\ncli.positional("files", "in", true)\n'
            'var p = cli.parse_or_throw(["-v", "--width=5", "a", "b"])\nprint p.flag("verbose"), p.integer("width"), p.list("files")\n'
            'var doc = html.parse("<ul><li>one<li class=x>two</ul><p>a &amp; b")\n'
            'print html.query_all(doc, "li").length, doc\n',
            'example.com 8443 /a/b {"x": "1", "y": "two words"} http://a/b/g\n'
            "15511210043330985984000000 15511210043330985984 1180591620717411303424\n"
            "0.3 2.68 0.125\ntrue 5 [\"a\", \"b\"]\n"
            '2 <ul><li>one</li><li class="x">two</li></ul><p>a &amp; b</p>\n',
        ),
        "random_module": (
            "import random\n"
            "random.seed(42)\nvar a = random.integer(1, 1000000)\nvar xs = [1, 2, 3, 4, 5, 6]\nrandom.shuffle(xs)\n"
            "var first = xs.copy()\nrandom.seed(42)\nrandom.integer(1, 1000000)\nvar ys = [1, 2, 3, 4, 5, 6]\nrandom.shuffle(ys)\n"
            "print string(first) == string(ys), a >= 1 and a <= 1000000\nys.sort()\nprint ys, random.below(1), random.choice([\"only\"])\n"
            "var r = random.random()\nvar u = random.uniform(5.0, 6.0)\n"
            "print r >= 0.0 and r < 1.0, u >= 5.0 and u < 6.0, random.normal(3.0, 0.0), random.chance(1.0), random.chance(0.0)\n"
            "var s = random.sample(xs, 6)\ns.sort()\nprint s, random.sample(xs, 0), random.shuffled([\"a\"]), random.weighted([\"no\", \"yes\"], [0.0, 2.0])\n"
            "try\n    random.sample(xs, 7)\ncatch ValueError e\n    print \"bad count\"\nend\n"
            "try\n    random.choice(xs.slice(0, 0))\ncatch IndexError e\n    print \"empty\"\nend\n",
            "true true\n[1, 2, 3, 4, 5, 6] 0 only\ntrue true 3 true false\n"
            '[1, 2, 3, 4, 5, 6] [] ["a"] yes\nbad count\nempty\n',
        ),
    }
)
POSITIVE.update(
    {
        "markup_html_attributes": (
            "import html.*\n"
            "print <div class=\"a\">x</div>, <div class='b'>y</div>, <div class=c>z</div>\n"
            "print <span class='it\"s {1 + 1}'>s</span>, <p class=a&amp;b>t</p>\n"
            "print <input type=checkbox checked class=box>, <input disabled={false}>\n"
            "print <option selected value=2>x</option>\n"
            "var items = [<li class=first>1</li>, <li class='second'>2</li>]\nprint items\n"
            "print <p>a<br>b<img src=x.png alt=pic>c<hr/></p>\n"
            "var a = 1\nvar b = 2\nvar c = 3\nvar d = 1\nprint a <b and c> d\n",
            '<div class="a">x</div> <div class="b">y</div> <div class="c">z</div>\n'
            '<span class="it&quot;s 2">s</span> <p class="a&amp;b">t</p>\n'
            '<input type="checkbox" checked="" class="box"> <input>\n'
            '<option selected="" value="2">x</option>\n'
            '[<li class="first">1</li>, <li class="second">2</li>]\n'
            '<p>a<br>b<img src="x.png" alt="pic">c<hr></p>\n'
            "true\n",
        ),
    }
)
NEGATIVE.update(
    {
        "unquoted_attribute_equals": ("import html.*\nprint <a href=/x?a=1>l</a>", "unquoted attribute values cannot contain ="),
        "attribute_missing_value": ("import html.*\nprint <p class=>x</p>", "attribute 'class' needs a value after '='"),
        "boolean_attribute_string": ('import html.*\nprint <input disabled="yes">', "boolean attribute 'disabled' requires bool"),
    }
)
NEGATIVE.update(
    {
        "private_field": (
            "class A\n    private int n = 1\nend\nprint A().n",
            "field 'n' is private to class A",
        ),
        "private_method": (
            "class A\n    private function f returns int\n        return 1\n    end\nend\nprint A().f()",
            "method 'f' is private to class A",
        ),
        "readonly_field": (
            "class A\n    readonly int n\nend\nvar a = A(1)\na.n = 2",
            "field 'n' is readonly",
        ),
        "data_enum_exhaustive": (
            "enum S\n    A(int x)\n    B\nend\nfunction f(S s) returns int\n    match s\n"
            "        case S.A(x) do\n            return x\n    end\nend\nprint f(S.B)",
            "match is not exhaustive (missing S.B)",
        ),
        "data_enum_base": ("enum S\n    A(int x)\nend\nvar s = S()", "enum S is constructed through a member"),
        "generic_bound": (
            "interface N\n    function n returns int\nend\nfunction f<T implements N>(T x) returns int\n"
            "    return x.n()\nend\nprint f(1)",
            "type argument int for T of f does not satisfy 'T implements N'",
        ),
        "missing_operator": ("class A\n    int n\nend\nprint A(1) * A(2)", "class A does not define operator *"),
        "defer_top_level": ('defer print "x"', "defer must be inside a function or block"),
        "destructure_tuple_length": ("var (a, b) = [1, \"x\", 2.0]", "cannot destructure a tuple of 3 elements into 2 names"),
    }
)
TRAPS.update(
    {
        "frozen_map": ('var m = {"a": 1}.freeze()\nm["b"] = 2', "cannot modify a frozen map"),
    }
)
MODULE_CASES.extend(
    [
        (
            "data_enum_across_modules",
            {
                "main.fw": "import shapes\nvar s = shapes.Shape.Circle(2.0)\nmatch s\n"
                "    case shapes.Shape.Circle(r) do\n        print r\n    else do\n        print 0\nend\n"
                "print shapes.Shape.Square(1.0) == shapes.Shape.Square(1.0)",
                "shapes.fw": "enum Shape\n    Circle(double r)\n    Square(double side)\nend",
            },
            "2\ntrue\n",
        ),
    ]
)

# 2.8 (beta-8): assert, named throw/catch, `then`, <json> literals, json load/dump, time helpers,
# string imports.
POSITIVE.update(
    {
        "beta8_errors": (
            'try\n    throw "MyError" with "custom failure"\ncatch "MyError" e\n    print "caught", e.name, e.message\nfinally\n    print "then ran"\nend\n'
            'try\n    throw "ValueError" with "bad"\ncatch ValueError v\n    print v.name, v.message\nend\n'
            'try\n    throw "Other" with "x"\ncatch "MyError" e\n    print "wrong"\ncatch e\n    print "any", e.name\nend\n'
            'try\n    assert 1 > 2 "math is broken"\ncatch AssertionError a\n    print a.message\nend\n'
            'try\n    assert(false, "paren form")\ncatch "AssertionError" a\n    print a.message\nend\n'
            'try\n    assert false\ncatch e\n    print e.message\nend\n'
            'assert 1 < 2 "fine"\nimport testing\ntesting.assert(true)\n',
            "caught MyError custom failure\nthen ran\nValueError bad\nany Other\nmath is broken\nparen form\nassertion failed\n",
        ),
        "beta8_json": (
            'import json\nvar doc = <json>{"name": "Ann", "tags": [1, 2, {"x": null}], "ok": true}</json>\n'
            'print json.as_string(doc["name"]), json.length(doc["tags"])\n'
            'class P\n    string name\nend\nP p = json.decode(doc)\nprint p.name\n'
            'print json.dumps(json.loads("[1, 2]")), json.dumps(<json>[]</json>)\n'
            'json.dump(doc, "beta8.json", 2)\nprint json.load("beta8.json")["ok"]\n'
            'import fs\nprint fs.read("beta8.json").contains("\\n  \\"name\\": \\"Ann\\"")\nfs.remove("beta8.json")\n',
            'Ann 3\nAnn\n[1,2] []\ntrue\ntrue\n',
        ),
        "beta8_time": (
            'import time\nvar t0 = time.monotonic()\ntime.sleep_ms(5)\ntime.delay(0.001)\n'
            'print time.elapsed(t0) >= 0.005, time.today().length, time.clock().length, time.unix() > 1700000000, time.millis() > 0, time.timestamp().ends_with("Z")\n',
            "true 10 8 true true true\n",
        ),
        "beta8_string_imports": (
            'import "math"\nimport "json" as j\nprint math.sqrt(16.0), j.kind(j.parse("1"))\n',
            "4 number\n",
        ),
    }
)
NEGATIVE.update(
    {
        "json_literal_invalid": ("var x = <json>{\"a\": }</json>\n", "invalid JSON in <json> literal"),
        "json_literal_unterminated": ("var x = <json>{}\n", "unterminated <json> literal"),
        "throw_named_types": ('throw "A" with 3\n', "throw ... with expects an error type or a string name"),
        "throw_named_needs_with": ('throw "A" "message"\n', "expected 'with' before the message"),
        "throw_named_comma": ('throw "A", "message"\n', "expected 'with' before the message"),
        "import_path_alias": ('import "lib/1x.fw"\n', "add `as name`"),
        "import_native_missing": ("import c nothing_here\n", "C source for 'nothing_here' not found"),
    }
)


UNITS_PRELUDE = """unitns time
unit time.s = 1
unit time.min = 60
unit time.h = 3600
unitns metric_length
unit metric_length.cm = 0.01
unit metric_length.m = 1
unit metric_length.km = 1000
unitns metric_speed
unit metric_speed.mps = 1
unit metric_speed.kmph = 0.2777777777777778
unitconv 1metric_length.m / 1time.s = 1metric_speed.mps
"""
POSITIVE.update(
    {
        "error_declarations": (
            """error BadInput
error HttpFailure(int status)
function check(int x) returns int
    if x < 0 do
        throw BadInput with "x must not be negative, got {x}"
    end
    return x
end
try
    check(-3)
catch BadInput e
    print "bad:", e.message
end
try
    throw HttpFailure(503) with "upstream down"
catch HttpFailure e
    print e.status, e.message
end
try
    throw "Timeout" with "took too long"
catch "Timeout" e
    print e.name, e.message
end
try
    throw ValueError with "nope"
catch ValueError e
    print "value:", e.message
end
try
    throw BadInput with "any"
catch e
    print e.name, e.message
end
try
    throw BadInput
catch "BadInput" e
    print "[{e.message}]"
end
class Custom
    int code
    string message = "default"
end
try
    throw Custom(7) with "custom"
catch Custom c
    print c.code, c.message
end""",
            "bad: x must not be negative, got -3\n503 upstream down\nTimeout took too long\n"
            "value: nope\nBadInput any\n[]\n7 custom\n",
        ),
        "negated_aliases": (
            """bool enabled/disabled = true
print enabled, disabled
disabled = true
print enabled, disabled
enabled = true
print "{disabled}", not disabled
function flip() returns void
    disabled = not disabled
end
flip()
print enabled
var check = function() returns bool => disabled
print check()
if disabled do
    print "off"
end""",
            "true false\nfalse true\nfalse true\nfalse\ntrue\noff\n",
        ),
        "reactive_when_computed": (
            """reactive bool playerAlive/playerDead = true
when playerDead do
    print "Game over!"
end
print "playing"
playerAlive = false
playerDead = true
playerAlive = true
playerDead = true
reactive int score = 5
when score > 3 do
    print "already", score
end
computed bool winning = score >= 10
when winning do
    print "winning at", score
end
function add(int n) returns void
    score += n
end
add(4)
add(2)
score = 0
score = 12
print winning
function local(int target) returns void
    reactive int x = 0
    when x == target do
        print "hit", x
    end
    for i in [1, 2, 3] do
        x = i
    end
end
local(2)
local(3)
reactive string name = "a"
computed string shout = name.upper() + "!"
computed int size = shout.length
when size > 3 do
    print shout
end
name = "abc"
var rename = function(string s) returns void
    name = s
end
rename("z")
print shout, size""",
            "playing\nGame over!\nGame over!\nalready 5\nwinning at 11\nalready 12\nwinning at 12\ntrue\n"
            "hit 2\nhit 3\nABC!\nZ! 2\n",
        ),
        "units": (
            UNITS_PRELUDE
            + """int[metric_length] length = 100m
float[metric_length] distance = 0.32km
print length, distance in cm
int[time] duration = 15s
print type(duration), unit(duration), unitns(duration), duration in time.min
int[metric_length] a = 100m
int[metric_length] b = 2km
print a + b, a < b, b - a, a == 10000cm, a != 1m, a >= b
print length in cm, 1cm in metric_length.m
print -a, a * 3, 3 * a, a // 3, a / 4, a / b
var speed = 100m / 10s
print speed, speed in kmph, type(speed), unitns(speed)
print 36km / 1h in kmph, speed * 2s, 72km / 10metric_speed.mps
float[time] t = 15s
print t, t + 1.5min, type(t)
int[metric_length][] lengths = [1m, 50cm, 2km]
print lengths, lengths[1] + lengths[0], length.value, 15s.value
function twice(int[metric_length] x) returns int[metric_length]
    return x * 2
end
print twice(5km)
set<int[metric_length]> s = {100cm, 1m, 2m}
print s.length
int[time] total = 0s
total += 1min
total += 30s
print total, total in time.min
reactive int[time] elapsed = 0s
when elapsed >= 2min do
    print "two minutes at", elapsed
end
elapsed += 90s
elapsed += 30s
print type(5), type("x")
i32[time] small = 90s
u8[metric_length] tiny = 3m
double[time] precise = 2.5min
print small in time.min, tiny + 50cm, type(precise), precise, small < precise""",
            "100m 32000cm\nint s time 0.25min\n2100m true 1900m true true false\n"
            "10000cm 0.01m\n-100m 300m 300m 33m 25m 0.05\n10mps 36kmph float metric_speed\n"
            "36kmph 20m 7200s\n15s 105s float\n[1m, 50cm, 2km] 150cm 100 15\n10km\n2\n90s 1.5min\n"
            "two minutes at 120s\nint string\n1.5min 350cm float 2.5min true\n",
        ),
        "unit_libraries": (
            """import metric
import time
float[length] dist = 2.5km
print dist, dist in m, unitns(dist)
var speed = 100m / 10s
print speed, speed in kmph, speed * 2s, 2s * speed, 72km / 10speed.mps
print 3m * 4m, 3m * 4m * 2m, (3m * 4m * 2m) in l
int[time] dur = 90s
print dur in min, dur in time.min, type(dur), 1wk in d
i32[weight] w = 3kg
print w + 500g, w in t
""",
            "2.5km 2500m length\n10mps 36kmph 20m 20m 7200s\n12m2 24m3 24000l\n1.5min 1.5min int 7d\n"
            "3500g 0.003t\n",
        ),
        "unit_equivalences": (
            """import metric
import imperial
import time
print 1m + 1ft, 1ft + 1m, 1m - 1ft
print 1m > 1ft, 1ft == 0.3048m, 1inch < 3cm, 1mi / 1km
print 5ft in cm, 1km in mi, 2lb in kg, 1gal in l, 1acre in m2, 60mph in kmph
float[imperial.length] run = 5mi
float[metric.length] total = 10km
print total + run, run + total
unitns money
unit money.cent = 1
unit money.eur = 100
unitns cash
unit cash.coin = 1
unitconv 1money.eur = 50cash.coin
print 1eur + 10coin, 10coin + 1eur, 3coin in cent, 2eur > 99coin""",
            "1.3048m 4.28083989501312ft 0.6952m\ntrue true true 1.609344\n"
            "152.4cm 0.621371192237334mi 0.90718474kg 4.54609l 4046.8564224m2 96.56064kmph\n"
            "18.04672km 11.2137119223733mi\n1.2eur 60coin 6cent true\n",
        ),
        "unit_libraries_both": (
            """import metric
import imperial
import time
float[metric.length] a = 1km
float[imperial.length] b = 1mi
print a in m, b in ft, 60mi / 1h in mph, 1gal in pt, 1acre in sqft
print 3ft * 2ft, 14lb in st
""",
            "1000m 5280ft 60mph 8pt 43560sqft\n6sqft 1st\n",
        ),
        "when_plain_variables": (
            """import time
int[time] delay = 1000ms
when delay == 3000ms do
    print "reached", delay
end
function bump() returns void
    delay += 1000ms
end
bump()
bump()
bool on/off = true
when off do
    print "off"
end
on = false
int n = 1
computed int twice = n * 2
n = 4
print twice
""",
            "reached 3000ms\noff\n8\n",
        ),
        "sleep_quantities": (
            """import time
import time.time
int[time] delay = 2ms
var start = time.monotonic()
time.sleep delay
time.sleep 1ms
time.sleep 0.001
time.sleep 0
time.sleep (delay in s).value
time.sleep_ms 1
time.sleep_ms 1ms
time.delay delay
print time.monotonic() - start >= 0.009
""",
            "true\n",
        ),
        "grouped_argument_member": (
            """var xs = [1, 2]
xs.push (3 + 4) * 2
print ("abc").upper(), (1 + 2) * 3
print ([1, 2, 3])[1]
print xs
""",
            "ABC 9\n2\n[1, 2, 14]\n",
        ),
        "import_repeated": ("import math\nimport math\nprint math.floor(2.5)\n", "2\n"),
        "run_bodies": (
            """function greet(string who) returns void
    print "hello", who
end
function run() returns void
    print "ran"
end
var x = 3
if x > 5 run greet("big")
else if x > 2 run greet("medium")
else run greet("small")
if x == 3 run print "three" else run print "other", x
if x == 4 run print "four"
if true do
    if x == 1 run print "one"
else do
    print "wrong else"
end
if false do
    print "no"
else run print "else run"
for i in [1, 2] run print i
for k, v in {"a": 1} run print k, v
var items = [7, 8]
while items.length > 0 run print items.pop()
var score = 0
when score > 2 run print "score", score
score = 1
score = 5
if true run run()
var n = 0
function tick() returns void
    n += 1
    print "tick", n
end
class Box
    function open() returns void
        print "open"
    end
end
var box = Box()
while n < 2 run tick
if n == 2 run box.open
else run tick
if false run tick
else if true run greet "bare"
for i in [1] run tick
if true run run
""",
            "hello medium\nthree\nelse run\n1\n2\na 1\n8\n7\nscore 5\nran\ntick 1\ntick 2\nopen\n"
            "hello bare\ntick 3\nran\n",
        ),
        "reactive_when_else": (
            """reactive int score = 0
when score >= 3 do
    print "up", score
else do
    print "down", score
end
score = 1
score = 4
score = 5
score = 0
score = 9
int hp = 5
when hp > 3 run print "healthy" else run print "hurt"
hp = 2
hp = 6
bool open = false
when open run print "opened"
else run print "closed"
open = true
open = false
""",
            "up 4\ndown 0\nup 9\nhealthy\nhurt\nhealthy\nopened\nclosed\n",
        ),
        "reactive_when_fields": (
            """class Player
    string name
    int health = 10
    function hit(int n) returns void
        this.health -= n
    end
end
var p = Player("a")
var q = Player("b")
when p.health <= 0 do
    print "down", p.name
else do
    print "up", p.name
end
p.hit(4)
q.hit(20)
p.hit(7)
p.health = 3
p = q
p = Player("c")
computed int total = p.health + q.health
print total
q.health = 1
print total
int[] xs = [0, 0]
when xs[1] > 2 run print "xs", xs[1]
xs[1] = 5
xs[0] = 7
""",
            "down a\nup a\ndown b\nup c\n0\n11\nxs 5\n",
        ),
        "reactive_when_functions": (
            """var px = 0
var py = 0
function far() returns bool
    return length() > 25
end
function length() returns int
    return px * px + py * py
end
when far() do
    print "far", px, py
else do
    print "near", px, py
end
px = 3
py = 4
py = 5
px = 0
py = 0
class Door
    bool locked = true
    function open() returns bool
        return not this.locked
    end
end
var door = Door()
when door.open() run print "door open"
door.locked = false
""",
            "far 3 5\nnear 0 5\ndoor open\n",
        ),
        "reactive_defer_when": (
            """var y = 0.0
defer when y < -10 do
    print "fell", y
    y = 0
end
function fall() returns void
    y = -20
    print "in fall", y
    y = -5
end
fall()
print "after fall", y
function drop() returns void
    y = -20
    print "dropped"
end
drop()
print "after drop", y
var n = 0
while n < 3 do
    n += 1
    if n == 2 do
        y = -11
        print "set", y
    end
end
function scoped() returns void
    reactive int k = 0
    defer when k > 1 run print "k", k
    k = 1
    k = 2
    print "k set"
end
scoped()
""",
            "in fall -20\nafter fall -5\ndropped\nfell -20\nafter drop 0\nfell -11\nset 0\n"
            "k 2\nk set\n",
        ),
    }
)
NEGATIVE.update(
    {
        "run_assignment": ("var x = 0\nif true run x = 1\n", "'run' expects a function call"),
        "run_keyword": ("function f() returns int\n    if true run return 1\n    return 0\nend\n",
                        "'run' expects a function call, such as 'run greet()', not 'return'"),
        "run_not_call": ("var x = 0\nwhile x < 1 run 5\n", "'run' expects a function call"),
        "run_not_callable": ("var x = 0\nwhile x < 1 run x\n", "not callable"),
        "run_empty": ("for i in [1] run\n", "'run' expects a function call"),
        "run_then_end": ("if true run print 1\nend\n", "unexpected keyword 'end'"),
        "throw_with_no_message_field": (
            "class Plain\n    int x = 0\nend\nthrow Plain(1) with \"m\"\n",
            "needs an error type with a message field",
        ),
        "throw_with_no_message": ('error E\nthrow E with\n', "'with' expects a message"),
        "error_message_field": ("error E(string message)\n", "already have a message field"),
        "alias_not_bool": ("int on/off = 3\n", "negated aliases (name/negated) are only for bool"),
        "alias_var": ("var on/off = true\n", "negated aliases need the bool type"),
        "alias_compound": ("bool a/b = true\nb += 1\n", "assign it with ="),
        "when_parameter": (
            "function f(int x) returns void\n    when x > 1 do\n        print 1\n    end\nend\n",
            "parameters and loop variables are not watched",
        ),
        "sleep_not_number": ('import time\ntime.sleep "1"\n', "time.sleep expects seconds or a time quantity"),
        "sleep_wrong_unit": (
            "unitns length\nunit length.m = 1\nimport time\ntime.sleep 5m\n",
            "expects seconds or a time quantity, not int[length]",
        ),
        "computed_assign": (
            "reactive int a = 1\ncomputed int b = a * 2\nb = 5\n",
            "cannot assign to computed value 'b'",
        ),
        "computed_assign_into": (
            "int[] a = [1]\ncomputed int[] b = a\nb[0] = 5\n",
            "cannot assign into computed value 'b'",
        ),
        "when_else_if": ("bool a = true\nwhen a do\n    print 1\nelse if a do\n    print 2\nend\n", "expected"),
        "computed_constant": ("computed int c = 5\n", "a computed value must read a variable"),
        "reactive_const": ("reactive const int c = 5\n", "cannot be const"),
        "units_namespaces": (
            UNITS_PRELUDE + "print 1m + 1s\n",
            "cannot use + on int[metric_length] and int[time]",
        ),
        "units_plain_number": (UNITS_PRELUDE + "int[time] t = 5\n", "give the number a unit"),
        "units_to_number": (UNITS_PRELUDE + "int x = 5s\n", "use .value for the number"),
        "units_add_number": (UNITS_PRELUDE + "print 5s + 1\n", "give the number a unit"),
        "units_unknown": ("print 5px\n", "unknown unit 'px'"),
        "units_no_unitconv": (UNITS_PRELUDE + "print 1s * 1s\n", "no unitconv relates time * time"),
        "units_wrong_unit": (UNITS_PRELUDE + "print 5m in s\n", "s is a unit of time"),
        "units_ambiguous_namespace": (
            "import metric\nimport imperial\nfloat[length] x = 1m\n",
            "unit namespace 'length' is ambiguous",
        ),
        "units_library_not_imported": ("import time\nprint 5km\n", "unknown unit 'km'"),
        "units_literal_needs_import": ("import metric\nprint 1h\n", "unknown unit 'h' after 1; import time"),
        "units_no_equivalence": (
            "import metric\nimport time\nprint 1m + 1s\n",
            "cannot use + on int[length] and int[time]",
        ),
        "units_equivalence_same": (
            "unitns a\nunit a.x = 1\nunitconv 1a.x = 2a.x\n",
            "unitconv = relates two different namespaces",
        ),
        "units_old_unitns": ("unitns n for int, float\nunit n.a = 1\n", "unitns takes only a name"),
        "units_not_number": (
            "unitns n\nunit n.a = 1\nstring[n] s = \"x\"\n",
            "units apply only to numbers: string[n]",
        ),
        "units_unknown_namespace": ("int[nowhere] x = 0\n", "unknown unit namespace 'nowhere'"),
        "units_duplicate_unit": (
            "unitns n\nunit n.a = 1\nunit n.a = 2\n",
            "duplicate unit 'n.a'",
        ),
        "units_bad_factor": ("unitns n\nunit n.a = 0\n", "factor must be a positive number"),
        "units_ambiguous": (
            "unitns a\nunit a.m = 1\nunitns b\nunit b.m = 1\nprint 5m\n",
            "unit 'm' is ambiguous",
        ),
    }
)
TRAPS.update(
    {
        "declared_error_uncaught": (
            "error HttpFailure(int status)\nthrow HttpFailure(500) with \"fatal\"\n",
            "HttpFailure: fatal",
        ),
        "units_inexact_int": (
            "unitns len\nunit len.m = 1\nunit len.ft = 0.3048\nprint 1m + 1ft\n",
            "is not a whole number of ft",
        ),
    }
)


# Bodies in braces, `do`/`run`/`{` on later lines, and keywords in any case (2.40).
POSITIVE.update(
    {
        "brace_blocks": (
            r"""import html.*
enum Color { Red, Green }
enum Shape {
    Circle(double r)
    Dot
}
interface Named { function name() returns string }
class Base123 { int n = 1 }
class Foo extends Base123 implements Named {
    private int[] items = [1, 2]
    constructor(int k) { this.n = k }
    function bar returns int {
        return 123
    }
    function name() returns string { return "foo{this.n}" }
    static function make returns Foo { return Foo(9) }
}
struct P { int x; int y }
struct Q
{
    int x
}
class Match { int v = 3 }
class Weak { int x = 6 }
class Attr {
    string module = "m"
}
const int END = 4
function get(Match m) returns Match? { return m }
Match mm = Match()
function attr_module(Attr f) returns string { return f.module }
print attr_module(Attr()), Weak().x
print END, mm.v, "in {END} {1 If END == 4 Else 2}"
function area(Shape s) returns double {
    match s {
        case Shape.Circle(r) { return r * 2 }
        case Shape.Dot { return 0 }
    }
}
print area(Shape.Circle(2)), area(Shape.Dot)
print Foo(5).bar(), Foo.make().name(), P(1, 2).y, Q(3).x
var t = match 3 { case 1 => "a" case 3 => "c" else => "z" }
print t
var u = match 3 {
    case 1 => "a"
    else => "z"
}
print u
match 7 { case 1 { print "one" } case 7 { print "seven" } else { print "other" } }
match 8
{
    case 1
    do
        print 1
    else
    {
        print "eight"
    }
}
try { throw "Bad" with "no" } catch "Bad" e { print e.message } finally { print "fin" }
try
{
    print 1 // 0
}
catch NumericError e
{
    print "num"
}
try
    try { throw "A" with "a" } catch "B" e { print "b" }
catch Error e
    print "outer", e.message
end
for i in [1, 2] { print i }
for
i, v
in
["a"]
{ print i, v }
var c = 0
while c < 3 { c++ }
while c < 5 { ++c; if c == 4 { continue }; if c == 5 { break } }
print c
var m = {1: 2, 3: 4}
if 1 in m { print "in" }
if 3 in {1: 2, 3: 4} { print "map" } else { print "no" }
if x_in({1, 2}) { print "set" }
function x_in(set<int> s) returns bool { return 2 in s }
var f = function(int a) returns int { return a + 1 }
print f(1)
function apply(function(int) returns int g, int v) returns int { return g(v) }
print apply(function(int a) returns int {
    var z = a +
        1
    if z > 2 {
        return z
    }
    return -z
}, 5)
if c == 1 { print 1 } else if c == 5 { print "five" } else { print "?" }
if c == 1 {
    print 1
}
else if c == 6 do
    print 6
else {
    print "last"
}
if c == 5 do
    if c == 1 { print "x" }
    else { print "inner" }
end
if c == 1 do
    if c == 5 { print "x" }
else do
    print "outer else"
end
if c == 5 do
    if c == 1 run foo2
    else { print "inner run" }
end
function foo2 { print "foo2" }
function d { defer { print "deferred" }; print "body"; return }
d()
reactive int hp = 3
when hp == 0 { print "dead" } else { print "alive" }
hp = 0
hp = 1
unless c == 1 { print "unless" }
Print2 "x"
function Print2(string s) { print s }
PRIVATE CLASS Hidden { PUBLIC Static Function go() RETURNS Int2 { RETURN Int2() } }
class Int2 { }
print Not True, Null OTHERWISE 3
var g = 1 If c == 1 Else 2
print g
print <p>{c}</p>
function page returns element {
    var n = 2
    return <b class="x">{n} {{ok}}</b>
}
print page()
print "{apply(function(int q) returns int { return q * 2 }, 4)}"
""",
            'm 6\n4 3 in 4 1\n4 0\n123 foo9 2 3\nc\nz\nseven\neight\nno\nfin\nnum\nouter a\n1\n2\n0 a\n5\nin\nmap\nset\n2\n6\nfive\nlast\ninner\nouter else\ninner run\nbody\ndeferred\ndead\nalive\nunless\nx\nfalse 3\n2\n<p>5</p>\n<b class="x">2 {ok}</b>\n8\n',
        ),
        "split_headers_any_case": (
            r"""function show(string s)
    print s
end
function foo { print "foo" }
function bar() { print "bar" }
var x = 5
var y = 5
if x == 5 { print x }
if x == 5 {print x}
if(x==5){print(x)}
if x == 5 {
    print x
}
if x == 5
do
    print x
end
if x == 5

do

    print x

end
if
x == 5
do
print x
end
if

x == 5

{print x
}
if
x == 6
run
foo
else
if
y == 5
do
bar
end
If x == 5 dO
  print x
ELSE
  print y
ENd
if x == 6 { print x }
else
    print "bare"
    print y
end
if x == 5 do
    if y == 6 { print "inner" }
else
    print "outer"
end
unless x == 5 run foo else

    print "unless"
end
""",
            '5\n5\n5\n5\n5\n5\n5\n5\nbar\n5\nbare\n5\nunless\n',
        ),
    }
)
NEGATIVE.update(
    {
        "brace_unclosed": ("if true {\n    print 1\n", "unclosed delimiter"),
        "brace_then_end": ("if true { print 1 }\nend\n", "unexpected keyword 'end'"),
        "brace_statement_after": ("if true { print 1 } print 2\n", "expected end of statement"),
        "brace_closed_by_end": ("function f() {\n    print 1\nend }\n", "expected '}'"),
        "bare_else_unclosed": ("if true do\n    print 1\nelse\n    print 2\n", "expected 'end'"),
        "else_statement_without_do": ("if true do\n    print 1\nelse print 2\nend\n", "expected 'do'"),
        "header_without_body": ("if true\nprint 1\n", "expected 'do'"),
        "keyword_any_case_reserved": ("print 1 + While\n", "unexpected keyword 'while'"),
    }
)


class CompilerTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix="flywheel-test-")
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.source = self.root / "case.fly"

    def command(self, *args, timeout=45):
        return subprocess.run(
            [COMPILER, *map(str, args)],
            cwd=self.root,
            check=False,
            capture_output=True,
            text=True,
            encoding="utf-8",
            timeout=timeout,
        )

    def test_native_programs(self):
        for name, (source, expected) in POSITIVE.items():
            for opt in ("-O0", "-O3"):
                with self.subTest(name=name, optimization=opt):
                    self.source.write_text(source, encoding="utf-8")
                    exe = self.root / ("program.exe" if os.name == "nt" else "program")
                    result = self.command("--build", self.source, opt, "-o", exe)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    # Executing independently confirms there is no source interpreter dependency.
                    result = subprocess.run(
                        [str(exe)],
                        cwd=self.root,
                        check=False,
                        capture_output=True,
                        text=True,
                        encoding="utf-8",
                        timeout=15,
                    )
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stdout, expected)

    def test_input(self):
        for name, (source, stdin, expected) in INPUT_CASES.items():
            for opt in ("-O0", "-O3"):
                with self.subTest(name=name, optimization=opt):
                    self.source.write_text(source, encoding="utf-8")
                    exe = self.root / ("input.exe" if os.name == "nt" else "input")
                    result = self.command("--build", self.source, opt, "-o", exe)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    result = subprocess.run(
                        [str(exe)],
                        check=False,
                        input=stdin,
                        capture_output=True,
                        text=True,
                        encoding="utf-8",
                        timeout=15,
                    )
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stdout, expected)

    def test_input_prompt_is_flushed(self):
        import queue
        import threading

        self.source.write_text('print input("Name: ")', encoding="utf-8")
        exe = self.root / ("prompt.exe" if os.name == "nt" else "prompt")
        result = self.command("--build", self.source, "-O3", "-o", exe)
        self.assertEqual(result.returncode, 0, result.stderr)
        process = subprocess.Popen(
            [str(exe)],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
        )
        prompts = queue.Queue()
        reader = threading.Thread(
            target=lambda: prompts.put(process.stdout.read(6)), daemon=True
        )
        reader.start()
        try:
            self.assertEqual(prompts.get(timeout=5), "Name: ")
            reader.join(timeout=5)
            stdout, stderr = process.communicate("Ada\n", timeout=5)
            self.assertEqual(process.returncode, 0, stderr)
            self.assertEqual(stdout, "Ada\n")
        finally:
            if process.poll() is None:
                process.kill()
            process.communicate(timeout=5)
            reader.join(timeout=5)

    def test_web_build(self):
        # flywheel --web: wasm through Emscripten, run here under node. Skipped without them.
        if shutil.which("node") is None:
            self.skipTest("node is not installed")
        (self.root / "data.txt").write_text("from /app", encoding="utf-8")
        self.source.write_text(
            "import fs\nimport time\nimport thread\n"
            "class P\n    int x\n    double y\nend\n"
            "P[] ps = []\nfor i in 0..<4 do\n    ps.push(P(i, double(i) * 1.5))\nend\n"
            "print ps.length, ps[3].y, fs.read(\"data.txt\")\n"
            "time.sleep(0.01)\n"
            "function work() returns int\n    return 6 * 7\nend\n"
            "print (spawn work()).join()\n"
            "thread.channel<int> c = thread.channel(1)\nc.send(1)\n"
            "try\n    c.send(2)\ncatch e\n    print \"full\"\nend\n"
            "try\n    throw \"Boom\" with \"went boom\"\ncatch \"Boom\" e\n    print e.message\nend\n"
            "import os\ntry\n    os.run([\"ls\"])\ncatch \"ProcessError\" e\n    print \"no processes\"\nend\n",
            encoding="utf-8",
        )
        result = self.command("--web", self.source, "-o", self.root / "out" / "case.js")
        if result.returncode and ("Emscripten" in result.stderr or "web runtime" in result.stderr):
            self.skipTest("Flywheel was built without the web runtime, or Emscripten is missing")
        self.assertEqual(result.returncode, 0, result.stderr)
        for name in ("case.js", "case.wasm", "case.data"):
            self.assertTrue((self.root / "out" / name).exists(), name)
        # From another directory: the .data file is found beside the script.
        run = subprocess.run(
            ["node", str(self.root / "out" / "case.js")],
            cwd=tempfile.gettempdir(),
            capture_output=True,
            text=True,
            encoding="utf-8",
            timeout=60,
        )
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertEqual(run.stdout, "4 4.5 from /app\n42\nfull\nwent boom\nno processes\n")
        # An HTML page by default.
        result = self.command("--web", self.source)
        self.assertEqual(result.returncode, 0, result.stderr)
        page = (self.root / "case.html").read_text(encoding="utf-8")
        self.assertRegex(page, r'id="?canvas')  # emcc minifies the page
        self.assertIn("case.js", page)

    # Programs that must print the same natively and from a jar.
    JAR_SAME = {
        "numbers": """int big = 9007199254740993
double d = 1
float f = float(0.1)
print big, d, f, float(2) * 2.5, float(2) / 3
print 7 / 2, 7 // 2, -7 // 2, -7 % 3, 7.5 % 2, 7.9 // 2, 1 / 0
print 2 ** 10, 3 ** 0, 2.0 ** 0.5, 1 ** 1000000, (-3) ** 3
print 1e20, 0.1 + 0.2, 1e-5, 1e15, 123456789012345678.0, 100000.0 * 10, 1.5e300, 0.0001, -0.0, 3.0
print int(-3.9), double(big), -9223372036854775808
int n = 5
n += 2
n *= 3
n -= 1
n //= 2
n %= 7
n++
n--
print n, -n, +n, 5 == 5.0, 1 < 2.5
""",
        "text": """string s = "é\\t\\"q\\" \\u{1F600} {{}}"
s += "!"
print s, "", "x"
print "{1}{2.5}{true}{s}", "a" == "a", "a" != "b"
print string(5) + string(false)
""",
        "logic": """function loud(string name, bool result) returns bool
    print "asked", name
    return result
end
print loud("a", false) and loud("b", true), loud("c", true) or loud("d", false)
print not (1 > 2 or 2 > 3) and true
function middle returns int
    print "middle"
    return 5
end
print 1 < middle() <= 5 < 9, 9 < middle() < 10
print 1 == 1 == 1
bool flag = 3 >= 3
if flag do
    print "yes"
else do
    print "no"
end
unless flag run print "never"
print "big" if 5 > 3 else "small", 1 if flag else 2
print true == false, true != false
""",
        "loops": """for i in 0..3 do
    if i == 1 do
        continue
    end
    print i
end
for i in 5..1 do
    print "never"
end
for i in 0..<10 do
    for j in 0..<10 do
        if j == 2 do
            break
        end
        print i * 10 + j
    end
    if i == 1 do
        break
    end
end
for i in 9223372036854775806..9223372036854775807 do
    print i
end
int n = 0
while true do
    n += 1
    if n > 3 do
        break
    end
end
print n
for i in 0..<2 run print i
""",
        "functions": """int count = 0
function bump(int by = 1, string label = "n") returns int
    count += by
    return count
end
function inferred(int x)
    return double(x) / 4
end
function factorial(int n) returns int
    if n <= 1 do
        return 1
    end
    return n * factorial(n - 1)
end
function forever returns int
    while true do
        count += 1
        if count > 20 do
            return count
        end
    end
    return 0
end
function nothing
    if count > 1000 do
        return
    end
    print "nothing", count
end
print bump(), bump(5), bump(label="x"), bump(by=2, label="y")
print factorial(20), forever(), inferred(5)
nothing
nothing()
var count2 = count
if true do
    int count2 = 1
    count2 += 1
    print count2
end
print count2
""",
    }
    # One unsupported or wrong program per line of the message, with where it is reported.
    JAR_ERRORS = [
        ("import sqlite\nvar d = sqlite.open(\":memory:\")", "2:", "the sqlite module needs native code in the jar"),
        ("import ffi\nprint ffi.open(\"m\")", "2:", "the ffi module needs native code in the jar"),
        ("import c \"native.c\"\nprint native.one()", "1:", "an import of native code needs native code in the jar"),
        ("import java no.such.Thing\nprint 1", "1:", "Java class 'no.such.Thing' not found"),
        ("import java java.lang.Math\nprint Math.nope(1)", "2:", "has no public static method 'nope'"),
        ("import java java.lang.Math\nprint Math.max(true, 1)", "2:", "no java.lang.Math.max fits (bool, int)"),
        ("import java java.util.ArrayList\nArrayList().add([1])", "2:", "fits (int[])"),
        ("import java java.util.AbstractList\nvar a = AbstractList()", "2:", "is abstract"),
        ("import java java.util.ArrayList\nprint ArrayList.size()", "2:", "is an instance method; call it on an object"),
        ("import java java.util.ArrayList\nprint ArrayList", "2:", "'java.util.ArrayList' is a Java class; call it with ()"),
        ("import java java.awt.Point\nprint Point(1, 2).nope", "2:", "has no public field 'nope'"),
    ]
    JAR_JAVA = """import shapes
import java java.util.ArrayList
import java java.util.List
import java java.lang.Math
import java java.lang.Integer
import java java.lang.Object as Any
import java java.lang.System
import java java.awt.Point
var xs = ArrayList()
xs.add("a")
xs.add(5)
xs.add(2.5)
xs.add(true)
List some = xs.subList(0, 2)
print xs, xs.size(), some, some == xs.subList(0, 2), some == xs, string(some)
print Math.max(3, 4), Math.abs(-2.5), Math.abs(-2), Math.PI, Integer.MAX_VALUE, shapes.parse("12345678901234567890"), shapes.made
string? missing = System.getenv("FLYWHEEL_NOT_SET")
print missing == null, missing otherwise "none"
for code in [function() => string(xs.get(99)), function() => string(Integer.parseInt("zz")), function() => string(Integer.parseInt("1"))] do
    try
        print code()
    catch Error e
        print e.name, e.message
    end
end
try
    print Integer.toHexString(4294967296)
catch "ArithmeticException" e
    print e.message
end
var p = Point(3, 4)
p.translate(1, 1)
print p.x, p.getY(), p
Any first = xs.get(0)
print first is string, first is Integer, first as string, (first as Integer?) == null
try
    print first as Integer
catch "ClassCastException" e
    print "no"
end
List[] lists = [xs, ArrayList()]
map<string, Point> points = {"p": p}
print lists.length, lists[1].isEmpty(), points["p"].x
function size(List l) returns int
    return l.size()
end
var t = spawn size(xs)
print t.join()
"""
    JAR_JAVA_OUTPUT = """[a, 5, 2.5, true] 4 [a, 5] true false [a, 5]
4 2.5 2 3.14159265358979 2147483647 12345678901234567890 1
true none
IndexOutOfBoundsException Index 99 out of bounds for length 4
NumberFormatException For input string: "zz"
1
integer overflow
4 5 java.awt.Point[x=4,y=5]
true false a true
no
2 true 4
4
"""

    def test_jar(self):
        # flywheel --jar: Java bytecode, and with --native a native library, run by java -jar.
        from concurrent.futures import ThreadPoolExecutor

        java, javac, javap = (shutil.which(t) for t in ("java", "javac", "javap"))
        if not (java and javac and javap):
            self.skipTest("a JDK is not installed")
        version = re.search(r"javac (\d+)", subprocess.run([javac, "-version"], capture_output=True, text=True).stdout)
        if not version or int(version[1]) < 17:
            self.skipTest("the jars need Java 17")

        def run(jar, *arguments, cwd=None, env=None):
            return subprocess.run([java, "-Xverify:all", "-jar", str(jar), *arguments], capture_output=True, text=True,
                                  encoding="utf-8", timeout=180, cwd=cwd, env=env, stdin=subprocess.DEVNULL)

        def build(name, text, *flags):
            source = self.root / f"{name}.fw"
            source.write_text(text, encoding="utf-8")
            return self.command("--jar", *flags, source, "-o", self.root / f"{name}.jar", timeout=180)

        # The suite's programs print the same from a jar. Those that need native code say so.
        programs = {**{f"same_{k}": (v, None) for k, v in self.JAR_SAME.items()}, **POSITIVE}
        needsNative = {"sqlite_bundled", "ffi_libc_libm", "desktop_values", "desktop_invalid_values",
                       "bare_desktop_constructors", "first_class_methods_and_constructors"}

        def same(item):
            name, (text, expected) = item
            here = self.root / "same" / name
            here.mkdir(parents=True)
            source = here / "case.fw"
            source.write_text(text, encoding="utf-8")
            built = self.command("--jar", source, "-o", here / "case.jar", timeout=180)
            if expected is None:
                native = self.command(source)
                expected = native.stdout
            return name, expected, built, run(here / "case.jar", cwd=here) if built.returncode == 0 else None

        with ThreadPoolExecutor(os.cpu_count() or 2) as pool:
            for name, expected, built, ran in pool.map(same, programs.items()):
                with self.subTest(name):
                    if name in needsNative:
                        self.assertEqual(built.returncode, 1)
                        self.assertIn("use --jar --native", built.stderr)
                    else:
                        self.assertEqual(built.returncode, 0, built.stderr)
                        self.assertEqual((ran.returncode, ran.stdout), (0, expected), ran.stderr)

        # Errors have the same tracebacks, and arguments and exit statuses pass through.
        failing = "import os\nfunction f(int n) returns int\n    return 1 // n\nend\nprint __file__, __dir__, os.args()\nif os.args().length == 1 do\n    os.exit(7)\nend\nprint f(0)\n"
        for name, flags in (("portable", ()), ("native", ("--native",))):
            with self.subTest(name):
                self.assertEqual(build(name, failing, *flags).returncode, 0)
                jar = self.root / f"{name}.jar"
                place = f"{jar.resolve().as_posix()} {jar.resolve().parent.as_posix()}"
                result = run(jar, "é")
                self.assertEqual((result.returncode, result.stdout), (7, f'{place} ["é"]\n'), result.stderr)
                result = run(jar, cwd=self.root)
                expected = self.command(self.root / f"{name}.fw")
                self.assertEqual((result.returncode, result.stdout), (1, f"{place} []\n"))
                self.assertEqual(result.stderr, expected.stderr)

        # Java classes, in both kinds of jar.
        (self.root / "shapes.fw").write_text(
            "import java java.math.BigInteger\nint made = 0\n"
            "function parse(string s) returns BigInteger\n    made += 1\n    return BigInteger(s)\nend\n",
            encoding="utf-8")
        for name, flags in (("interop", ()), ("interop_native", ("-n",))):
            with self.subTest(name):
                result = build(name, self.JAR_JAVA, *flags)
                self.assertEqual(result.returncode, 0, result.stderr)
                result = run(self.root / f"{name}.jar")
                self.assertEqual((result.returncode, result.stdout, result.stderr), (0, self.JAR_JAVA_OUTPUT, ""))

        # What only native code can do.
        (self.root / "native.c").write_text("int one(void) { return 1; }\n", encoding="utf-8")
        result = build("all", 'import c "native.c"\nimport sqlite\nvar d = sqlite.open(":memory:")\n'
                       'd.execute("create table t (x)")\nprint native.one(), d.query("select count(*) as n from t")\n', "-n")
        self.assertEqual(result.returncode, 0, result.stderr)
        result = run(self.root / "all.jar")
        self.assertEqual((result.returncode, result.stderr, result.stdout[:2]), (0, "", "1 "))

        # Uncaught errors link to an article, or to the `docs` of the program's own error type.
        for name, source, link in (("own", 'error Failed(int code) docs "https://example.com/failed"\nthrow Failed(3) with "boom"\n',
                                    "https://example.com/failed"),
                                   ("divide", "int n = 0\nprint 1 // n\n",
                                    "https://flywheel.polymorphia.dev/#/errors/division-by-zero")):
            self.assertEqual(build(name, source).returncode, 0)
            self.assertTrue(run(self.root / f"{name}.jar").stderr.endswith(f"\n{link}\n"))

        # The example, with its settings file; and Java code that calls a program.
        hello = self.root / "hello.jar"
        result = self.command("-j", Path(__file__).resolve().parent.parent / "examples" / "jar" / "hello.fw", "-o", hello)
        self.assertEqual(result.returncode, 0, result.stderr)
        result = run(hello)
        self.assertEqual((result.returncode, result.stdout),
            (0, "Hello from Flywheel!!!\n27 reaches 1 in 111 steps\n"
            "the larger of 3 and 7 is 7, and 2 to the 0.5 is 1.4142135623731\n"
            "Ada paid 1.10\nGrace paid 3.30\nJava says: For input string: \"three\"\n"
            "a java.math.BigDecimal keeps its zeros: 1.10\n"), result.stderr)
        with zipfile.ZipFile(hello) as jar:
            self.assertIsNone(jar.testzip())
            manifest = jar.read("META-INF/MANIFEST.MF").decode()
            self.assertIn("Main-Class: hello_flywheel.Main\r\n", manifest)
            self.assertIn("Implementation-Version: 1.0.0\r\n", manifest)
        self.assertEqual(build("broken", 'int[] xs = []\nprint xs[2]\n').returncode, 0)
        (self.root / "Use.java").write_text(
            "public class Use { public static void main(String[] a) {\n"
            "    hello_flywheel.Main.start(new String[0]);\n"
            '    System.out.println(hello_flywheel.Main.greeting("Java", 2) + hello_flywheel.Main.collatz(6));\n'
            "    try { hello_flywheel.Main.collatz(-9223372036854775807L); } catch (RuntimeException e) {\n"
            '        System.out.println(e.getMessage()); }\n'
            "    try { broken.Main.start(new String[0]); } catch (RuntimeException e) {\n"
            '        System.out.println(e.getMessage() + " " + e.getStackTrace()[0].getLineNumber()); }\n} }\n', encoding="utf-8")
        built = subprocess.run([javac, "-cp", os.pathsep.join((str(hello), str(self.root / "broken.jar"))), "-d", str(self.root), str(self.root / "Use.java")],
                               capture_output=True, text=True, timeout=120)
        self.assertEqual(built.returncode, 0, built.stderr)
        result = subprocess.run([java, "-cp", os.pathsep.join((str(hello), str(self.root / "broken.jar"), str(self.root))), "Use"],
                                capture_output=True, text=True, encoding="utf-8", timeout=120)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stderr, "")
        self.assertEqual(result.stdout.splitlines()[-3:], ["Hello from Java!!8", "NumericError: integer overflow",
                                                           "IndexError: index out of bounds 2"])

        def rejected(case):
            number, (text, where, message) = case
            return text, where, message, build(f"bad{number}", text)

        with ThreadPoolExecutor(4) as pool:
            for text, where, message, result in pool.map(rejected, enumerate(self.JAR_ERRORS)):
                with self.subTest(text):
                    self.assertEqual(result.returncode, 1, result.stdout)
                    self.assertIn(message, result.stderr)
                    self.assertRegex(result.stderr, r"bad\d+\.fw:" + re.escape(where))

        # Settings, flags, and natively compiled programs.
        self.source.write_text("print 1\n", encoding="utf-8")
        for settings, message in (("# Jar\n\n> id = Not OK\n", "cannot be a jar id"),
                                  ("# Jar\n\n> colour = red\n", "unknown jar setting 'colour'")):
            (self.root / "jar.cw").write_text(settings, encoding="utf-8")
            result = self.command("--jar", self.source)
            self.assertEqual(result.returncode, 1)
            self.assertIn(message, result.stderr)
            self.assertIn("jar.cw:3", result.stderr)
        (self.root / "jar.cw").write_text("# Jar\n\n> id = fine\n\n# Other\n\n> colour = red\n", encoding="utf-8")
        self.assertEqual(self.command("--jar", "--check", self.source).returncode, 0)
        for flags in (["--jar", "--run"], ["--jar", "--race"], ["--jar", "-O2"], ["--native"], ["--new"], ["--selftest"]):
            self.assertEqual(self.command(*flags, self.source).returncode, 2, flags)
        self.source.write_text("import java java.lang.Math\nprint Math.max(1, 2)\n", encoding="utf-8")
        result = self.command(self.source)
        self.assertEqual(result.returncode, 1)
        self.assertIn("import java java.lang.Math needs --jar", result.stderr)

    def test_process_streams(self):
        script = "import os, sys; print(sys.stdin.readline().strip()); print(os.environ['FW_PROCESS_TEST']); print('child error', file=sys.stderr)"
        source = (
            'import os\nprint "before"\nprint os.command(['
            + ", ".join(map(fly_string, [sys.executable, "-X", "utf8", "-c", script]))
            + "])"
        )
        self.source.write_text(source, encoding="utf-8")
        for opt in ("-O0", "-O3"):
            with self.subTest(optimization=opt):
                exe = self.root / ("process.exe" if os.name == "nt" else "process")
                result = self.command("--build", self.source, opt, "-o", exe)
                self.assertEqual(result.returncode, 0, result.stderr)
                result = subprocess.run(
                    [str(exe)],
                    check=False,
                    input="inherited input\n",
                    capture_output=True,
                    text=True,
                    encoding="utf-8",
                    timeout=15,
                    env={**os.environ, "FW_PROCESS_TEST": "inherited env"},
                )
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(
                    result.stdout, "before\ninherited input\ninherited env\n0\n"
                )
                self.assertEqual(result.stderr, "child error\n")

    @unittest.skipIf(os.name == "nt", "POSIX signal return codes")
    def test_process_signal(self):
        self.source.write_text(
            'import os\nprint os.command(["/bin/sh", "-c", "kill -TERM $$"])',
            encoding="utf-8",
        )
        result = self.command("--run", self.source, "-O3")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, "-15\n")

    def test_desktop_failure_cleanup(self):
        self.source.write_text(DESKTOP_FAILURE, encoding="utf-8")
        exe = self.root / ("desktop.exe" if os.name == "nt" else "desktop")
        result = self.command("--build", self.source, "-O3", "-o", exe)
        self.assertEqual(result.returncode, 0, result.stderr)
        result = subprocess.run(
            [str(exe)],
            cwd=self.root,
            check=False,
            capture_output=True,
            text=True,
            timeout=15,
            env={
                **os.environ,
                "FLYWHEEL_DESKTOP_BACKEND": str(self.root / "missing-backend"),
            },
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, "desktop error\ncleanup\n" * 2 + "true\n")

    def test_compile_errors(self):
        for name, (source, message) in NEGATIVE.items():
            with self.subTest(name=name):
                self.source.write_text(source, encoding="utf-8")
                result = self.command("--check", self.source)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(message, result.stderr)
                self.assertIn(": error:", result.stderr)

    def test_modules(self):
        cases = MODULE_CASES
        for name, files, expected in cases:
            for opt in ("-O0", "-O3"):
                with self.subTest(name=name, optimization=opt):
                    directory = self.root / (name + opt)
                    directory.mkdir()
                    for path, content in files.items():
                        target = directory / path
                        target.parent.mkdir(parents=True, exist_ok=True)
                        target.write_text(content, encoding="utf-8")
                    result = self.command("--run", directory / "main.fw", opt)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stdout, expected)

    def test_extend(self):
        entity = (
            'class Base\n    var kind = "base"\n    static int made = 7\n    private int secret = 1\n'
            '    function hello(string who) returns string\n        return "hi {who} from {self.kind}"\n'
            '    end\nend\n'
            'class Entity extends Base\n    var living = true\n    int count = 0\n'
            '    function isLiving returns bool\n        return self.living\n    end\n'
            '    function bump\n        this.count += 1\n    end\nend\n')
        main = (
            '# header\nextend entity.Entity\nfunction show\n    bump()\n    print count, kind, made\nend\n'
            'print isLiving()\nshow()\ncount = 10\ncount += 5\nliving = false\n'
            'print isLiving(), "{living} {count}"\nprint hello("bob")\n')
        (self.root / "entity.fw").write_text(entity, encoding="utf-8")
        self.source.write_text(main, encoding="utf-8")
        for opt in ("-O0", "-O3"):
            result = self.command("--run", self.source, opt)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout, "true\n1 base 7\nfalse false 15\nhi bob from base\n")
        for code, message in (('extend entity.Entity\nvar living = 1\n', "collides with 'living'"),
                              ('extend entity.Entity\nprint secret\n', "secret"),
                              ('extend entity.Missing\n', "no exported name")):
            self.source.write_text(code, encoding="utf-8")
            result = self.command("--check", self.source)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(message, result.stderr)
        self.source.write_text("var extend = 3\nprint extend\n", encoding="utf-8")
        self.assertEqual(self.command("--run", self.source).stdout, "3\n")

    def test_module_errors(self):
        for name, files, expected in MODULE_ERRORS:
            with self.subTest(name=name):
                directory = self.root / name
                directory.mkdir()
                for path, content in files.items():
                    target = directory / path
                    target.parent.mkdir(parents=True, exist_ok=True)
                    target.write_text(content, encoding="utf-8")
                result = self.command("--check", directory / "main.fw")
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(expected, result.stderr)

    def test_arc_borrowing_ir(self):
        ir = self.root / "borrowing.ll"
        self.source.write_text(
            'class User\nstring name\nend\nvar user=User("Danny")\nprint user.name',
            encoding="utf-8",
        )
        result = self.command("--check", self.source, "--emit-ir", ir)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("@fw_keep(", ir.read_text())
        self.source.write_text(
            'string text="before"\nfunction replace() returns string\ntext="after"\nreturn "!"\nend\nprint text+replace()',
            encoding="utf-8",
        )
        result = self.command("--check", self.source, "--emit-ir", ir)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("@fw_keep(", ir.read_text())

    def test_statement_diagnostics(self):
        for source, unexpected in [
            ("var x = 1 2", "2"),
            ("print 1 2", "2"),
            ("var x = 1, 2", ","),
        ]:
            with self.subTest(source=source):
                self.source.write_text(source, encoding="utf-8")
                result = self.command("--check", self.source)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(
                    f"expected end of statement, got '{unexpected}'", result.stderr
                )
                self.assertNotIn("nested calls", result.stderr)
        self.source.write_text(
            "ii function page() returns element\nend", encoding="utf-8"
        )
        result = self.command("--check", self.source)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("unknown or unimplemented callable 'ii'", result.stderr)
        self.assertNotIn("nested calls", result.stderr)

    def test_catch_name_warnings(self):
        self.source.write_text(
            'error BadInput\ntry\n    throw "EmptyKey" with "x"\ncatch "EmptyKye" e\n    print 1\n'
            'catch "badinput" e\n    print 2\ncatch "EmptyKey" e\n    print 3\ncatch "ValueError" e\n'
            "    print 4\nend\n",
            encoding="utf-8",
        )
        result = self.command("--run", self.source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, "3\n")
        self.assertIn('warning: catch "EmptyKye" never matches', result.stderr)
        self.assertIn('did you mean "EmptyKey"?', result.stderr)
        self.assertIn('did you mean "BadInput"?', result.stderr)
        self.assertEqual(result.stderr.count("warning:"), 2)
        # A name computed at run time could be anything, so there is nothing to warn about.
        self.source.write_text(
            'var n = "A"\ntry\n    throw n with "x"\ncatch "B" e\n    print 1\ncatch e\n    print 2\nend\n',
            encoding="utf-8",
        )
        result = self.command("--run", self.source)
        self.assertEqual(result.stdout, "2\n")
        self.assertNotIn("warning:", result.stderr)

    def test_runtime_errors(self):
        for name, (source, message) in TRAPS.items():
            for opt in ("-O0", "-O3"):
                with self.subTest(name=name, optimization=opt):
                    self.source.write_text(source, encoding="utf-8")
                    result = self.command("--run", self.source, opt)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(message, result.stderr)

    def test_tracebacks(self):
        # Uncaught errors print a traceback with source excerpts; --error prints the last one
        # without them.
        self.source.write_text(
            "function divide(int a, int b) returns int\n    return a // b\nend\n"
            "function total(int[] xs) returns int\n    int sum = 0\n    for x in xs do\n"
            "        sum += divide(100, x)\n    end\n    return sum\nend\n"
            'print "value {total([1, 0])}"\n',
            encoding="utf-8",
        )
        none = self.command("--error", self.source)
        self.assertEqual(none.returncode, 1)
        self.assertIn("no error recorded", none.stderr)
        for opt in ("-O0", "-O3"):
            with self.subTest(optimization=opt):
                result = self.command(self.source, opt)
                self.assertEqual(result.returncode, 1)
                self.assertIn(
                    "Flywheel runtime error: NumericError: integer division by zero\n"
                    "  at case.fly:2:14 in divide\n"
                    "     2 | return a // b\n"
                    "       |        ~~^^~~\n"
                    "  at case.fly:7:16 in total\n"
                    "     7 | sum += divide(100, x)\n"
                    "       |        ^^^^^^^^^^^^^^\n"
                    "  at case.fly:11:15 in <module>\n"
                    '    11 | print "value {total([1, 0])}"\n'
                    "       |               ^^^^^^^^^^^^^\n"
                    "https://flywheel.polymorphia.dev/#/errors/division-by-zero\n",
                    result.stderr,
                )
        last = self.command("-E", self.source)
        self.assertEqual(last.returncode, 0, last.stderr)
        self.assertIn(
            "Flywheel runtime error: NumericError: integer division by zero\n"
            "  at case.fly:2:14 in divide\n  at case.fly:7:16 in total\n"
            "  at case.fly:11:15 in <module>\n"
            "https://flywheel.polymorphia.dev/#/errors/division-by-zero\n",
            last.stderr,
        )
        self.assertNotIn("return a // b", last.stderr)
        # methods, rethrown errors, and folded recursion
        self.source.write_text(
            "class Account\n    int balance = 0\n    function take(int n)\n"
            '        throw "Short" with "need {n}"\n    end\nend\n'
            "function down(int n) returns int\n    if n == 0 do\n        Account().take(5)\n    end\n"
            "    return down(n - 1)\nend\n"
            "try\n    down(50)\ncatch Error e\n    throw e\nend\n",
            encoding="utf-8",
        )
        result = self.command(self.source)
        self.assertEqual(result.returncode, 1)
        self.assertIn("Flywheel runtime error: Short: need 5\n  at case.fly:4:9 in Account.take\n", result.stderr)
        self.assertIn("  at case.fly:9:9 in down\n", result.stderr)
        self.assertIn("  ... the same call 47 more times ...\n  at case.fly:14:5 in <module>\n", result.stderr)
        # a rethrow keeps where the error was thrown, then adds where it was thrown again
        self.assertIn("  at case.fly:16:5 in <module>\n    16 | throw e\n", result.stderr)
        # compile errors: the line, the column marked, and the record
        self.source.write_text("int count = 1\nprint count + missing\n", encoding="utf-8")
        result = self.command("--check", self.source)
        self.assertEqual(result.returncode, 1)
        self.assertIn("case.fly:2:15: error:", result.stderr)
        self.assertIn("    2 | print count + missing\n      |               ^^^^^^^\n"
                      "https://flywheel.polymorphia.dev/#/errors/undeclared-name\n", result.stderr)
        self.assertIn("case.fly:2:15: error:", self.command("--error", self.source).stderr)

    def test_error_docs(self):
        """Uncaught errors link to an article, or to the `docs` of the program's own error type."""
        pages = "https://flywheel.polymorphia.dev/#/errors/"
        declared = 'error Failed(int code) docs "https://example.com/failed"\n'
        stop = self.command
        cases = [
            (declared + 'throw Failed(3) with "boom"\n', "Failed: boom", "https://example.com/failed"),
            (declared + "throw Failed(3)\n", "Failed", "https://example.com/failed"),
            ('class Oops\n    string docs = "https://example.com/oops"\nend\nthrow Oops()\n', "Oops", "https://example.com/oops"),
            ('error Plain\nthrow Plain with "no"\n', "Plain: no", pages + "uncaught-error"),
            ('throw "Named" with "integer division by zero"\n', "Named: ", pages + "uncaught-error"),
            ('throw ValueError("something of my own")\n', "ValueError: something", pages + "value-error"),
            ("function f(int n) returns int\n    return f(n + 1) + 1\nend\nprint f(1)\n", "stack overflow", pages + "stack-overflow"),
            ("import thread\nfunction f(int n) returns int\n    return 1 // n\nend\nspawn f(0)\n",
             "in a spawned task", pages + "division-by-zero"),
            ("error A docs 5\n", "docs expects a link in quotes", pages + "error-docs"),
            ('error A docs "a{1}"\n', "docs expects a link in quotes", pages + "error-docs"),
            ('error A(string docs) docs "x"\n', "already has a docs field", pages + "error-docs"),
        ]
        for source, message, link in cases:
            with self.subTest(source=source):
                self.source.write_text(source, encoding="utf-8")
                result = stop(self.source)
                self.assertIn(message, result.stderr)
                self.assertIn(f"\n{link}\n", result.stderr)
        # the last error keeps its link; caught errors print none, and `docs` is a field
        self.source.write_text(cases[0][0], encoding="utf-8")
        stop(self.source)
        self.assertIn("\nhttps://example.com/failed\n", stop("--error", self.source).stderr)
        self.source.write_text(
            declared + "try\n    throw Failed(3)\ncatch Failed e\n    print e.code, e.docs\nend\n"
            "string docs = \"still a name\"\nprint docs\n", encoding="utf-8")
        result = stop(self.source)
        self.assertEqual((result.stdout, result.stderr), ("3 https://example.com/failed\nstill a name\n", ""))

    def test_error_articles(self):
        """docs/errors: the tables are up to date, and the examples do what the articles say."""
        from concurrent.futures import ThreadPoolExecutor

        root = Path(__file__).resolve().parent.parent
        check = subprocess.run([sys.executable, root / "tools" / "error-docs.py", "--check"], capture_output=True, text=True)
        self.assertEqual(check.returncode, 0, check.stdout + check.stderr)
        if not sys.platform.startswith("linux"):
            return  # some examples show messages of the system
        examples = []
        for article in sorted((root / "docs" / "errors").glob("*.md")):
            text = article.read_text(encoding="utf-8")
            for intro, code in re.findall(r"^(This causes it|This works|For example):\n\n```flywheel\n(.*?)^```", text, re.M | re.S):
                examples.append((article.stem, intro == "This causes it", code))
        self.assertGreater(len(examples), 400)

        def run(example):
            slug, fails, code = example
            folder = Path(tempfile.mkdtemp(dir=self.root))
            (folder / "main.fw").write_text(code, encoding="utf-8")
            result = subprocess.run([COMPILER, "main.fw"], cwd=folder, capture_output=True, text=True,
                                    errors="replace", stdin=subprocess.DEVNULL, timeout=60)
            if fails and not result.stderr.endswith(f"\nhttps://flywheel.polymorphia.dev/#/errors/{slug}\n"):
                return f"{slug} (causes it): {result.stderr or result.stdout}"
            if not fails and result.returncode:
                return f"{slug} (works): {result.stderr}"

        with ThreadPoolExecutor(min(8, os.cpu_count() or 1)) as pool:
            wrong = [w for w in pool.map(run, examples) if w]
        self.assertEqual(wrong, [], "\n".join(wrong))

    def test_sockets_stay_out_of_child_processes(self):
        import socket

        # The child outlives the connection. The peer must see it close anyway.
        self.source.write_text(
            "import io\nimport net\nimport os\n"
            'var server = net.listen("127.0.0.1", 0)\nprint server.port()\nio.flush()\n'
            "var client = server.accept()\n"
            f"int pid = os.process([{json.dumps(sys.executable)}, \"-c\", \"import time; time.sleep(30)\"]).start()\n"
            'client.close()\nserver.close()\ninput()\nos.kill(pid)\n',
            encoding="utf-8",
        )
        exe = self.root / ("sockets.exe" if os.name == "nt" else "sockets")
        result = self.command("--build", self.source, "-o", exe)
        self.assertEqual(result.returncode, 0, result.stderr)
        process = subprocess.Popen(
            [str(exe)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True
        )
        try:
            port = int(process.stdout.readline())
            with socket.create_connection(("127.0.0.1", port), timeout=10) as peer:
                self.assertEqual(peer.recv(1), b"")
            with self.assertRaises(OSError):
                socket.create_connection(("127.0.0.1", port), timeout=2)
        finally:
            process.communicate("\n", timeout=20)

    def test_http(self):
        import http.client
        import socket
        import time

        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        self.source.write_text(
            'import web\nimport html.*\nfunction page()\nreturn <><p>Hello &amp; HTTP</p></>\nend\nweb.serve "/", page, '
            + str(port),
            encoding="utf-8",
        )
        exe = self.root / ("server.exe" if os.name == "nt" else "server")
        result = self.command("--build", self.source, "-O3", "-o", exe)
        self.assertEqual(result.returncode, 0, result.stderr)
        process = subprocess.Popen(
            [str(exe)], cwd=self.root, stdout=subprocess.PIPE, stderr=subprocess.PIPE
        )
        try:
            deadline = time.monotonic() + 10
            while True:
                try:
                    connection = http.client.HTTPConnection(
                        "127.0.0.1", port, timeout=1
                    )
                    connection.request("GET", "/")
                    response = connection.getresponse()
                    break
                except OSError:
                    if process.poll() is not None:
                        self.fail(process.stderr.read().decode())
                    if time.monotonic() > deadline:
                        raise
                    time.sleep(0.02)
            self.assertEqual(response.status, 200)
            self.assertEqual(
                response.getheader("Content-Type"), "text/html; charset=utf-8"
            )
            self.assertEqual(response.read(), b"<p>Hello &amp; HTTP</p>")
            connection.close()
            for method, path, status in [
                ("GET", "/missing", 404),
                ("POST", "/", 405),
                ("GET", "/?x=1", 200),
            ]:
                connection = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
                connection.request(method, path)
                response = connection.getresponse()
                self.assertEqual(response.status, status)
                response.read()
                connection.close()
        finally:
            process.terminate()
            process.communicate(timeout=10)

    def start_url_server(self, source, opt):
        import queue
        import threading

        self.source.write_text(source, encoding="utf-8")
        exe = self.root / ("url-server.exe" if os.name == "nt" else "url-server")
        result = self.command("--build", self.source, opt, "-o", exe)
        self.assertEqual(result.returncode, 0, result.stderr)
        process = subprocess.Popen(
            [str(exe)],
            cwd=self.root,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
        )

        def stop():
            if process.poll() is None:
                process.terminate()
            process.wait(timeout=10)
            reader.join(timeout=2)
            process.stdout.close()
            process.stderr.close()

        self.addCleanup(stop)
        lines = queue.Queue()

        def read_lines():
            for line in process.stdout:
                lines.put(line.rstrip("\n"))
            lines.put(None)

        reader = threading.Thread(target=read_lines, daemon=True)
        reader.start()
        return process, lines

    def test_web_keepalive_chunked_ipv6_tls(self):
        import http.client
        import shutil
        import socket
        import ssl

        tls = shutil.which("openssl") is not None
        if tls:
            made = subprocess.run(
                ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout",
                 "key.pem", "-out", "cert.pem", "-days", "2", "-subj", "/CN=localhost"],
                cwd=self.root, capture_output=True,
            )
            tls = made.returncode == 0
        source = """import web
function echo(web.request r) returns string
    return "{r.method} {r.body}"
end
function hello() returns string
    return "hi"
end
print web.serve("/", hello, 0)
print web.route("POST", "/echo", echo, 0, "::1")
"""
        if tls:
            probe = socket.socket()
            probe.bind(("127.0.0.1", 0))
            free = probe.getsockname()[1]
            probe.close()
            source += f'print web.tls("cert.pem", "key.pem", {free})\nprint web.serve("/", hello, {free})\n'
        process, lines = self.start_url_server(source, "-O0")
        port = lambda url: int(url.split("://", 1)[1].rsplit(":", 1)[1].split("/")[0])
        plain = lines.get(timeout=30)
        v6 = lines.get(timeout=10)
        stalled = socket.create_connection(("127.0.0.1", port(plain)), timeout=5)
        self.addCleanup(stalled.close)
        stalled.send(b"GET / HTTP/1.1\r\n")
        connection = http.client.HTTPConnection("127.0.0.1", port(plain), timeout=5)
        self.addCleanup(connection.close)
        connection.request("GET", "/")
        response = connection.getresponse()
        self.assertEqual(response.read(), b"hi")
        self.assertEqual(response.getheader("Connection"), "keep-alive")
        first = connection.sock
        connection.request("GET", "/")
        self.assertEqual(connection.getresponse().read(), b"hi")
        self.assertIs(connection.sock, first)
        try:
            chunked = http.client.HTTPConnection("::1", port(v6), timeout=5)
        except OSError:
            chunked = None
        if chunked is not None:
            self.addCleanup(chunked.close)
            chunked.putrequest("POST", "/echo")
            chunked.putheader("Transfer-Encoding", "chunked")
            chunked.endheaders()
            for part in [b"hello ", b"chunked"]:
                chunked.send(b"%x\r\n%s\r\n" % (len(part), part))
            chunked.send(b"0\r\n\r\n")
            self.assertEqual(chunked.getresponse().read(), b"POST hello chunked")
        if tls:
            secure = lines.get(timeout=10)
            self.assertTrue(secure.startswith("https://127.0.0.1:"))
            self.assertEqual(lines.get(timeout=10), secure + "/")
            context = ssl.create_default_context()
            context.check_hostname = False
            context.verify_mode = ssl.CERT_NONE
            https = http.client.HTTPSConnection("127.0.0.1", port(secure), timeout=5, context=context)
            self.addCleanup(https.close)
            for _ in range(2):
                https.request("GET", "/")
                self.assertEqual(https.getresponse().read(), b"hi")
            # The HTTP client verifies the certificate against SSL_CERT_FILE and the host name.
            client = self.root / "client.fw"
            client.write_text(
                f'import web\nprint web.get("https://localhost:{port(secure)}/").body\n'
                f'try\n    web.get("https://127.0.0.1:{port(secure)}/")\n'
                "catch HttpError e\n    print e.message\nend\n",
                encoding="utf-8",
            )
            env = dict(os.environ, SSL_CERT_FILE=str(self.root / "cert.pem"))
            result = subprocess.run(
                [COMPILER, "--run", str(client)], cwd=self.root, env=env,
                capture_output=True, text=True, encoding="utf-8", timeout=30,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            got, refused = result.stdout.splitlines()
            self.assertEqual(got, "hi")
            self.assertIn("TLS handshake with 127.0.0.1 failed", refused)

    def test_tooling(self):
        tests = self.root / "suite"
        (tests / "nested").mkdir(parents=True)
        (tests / "test_ok.fw").write_text(
            "import testing\nfunction test_add() returns void\n    testing.assert_equal(1 + 1, 2)\nend\n"
            "function helper() returns void\n    testing.fail(\"not a test\")\nend\n",
            encoding="utf-8",
        )
        (tests / "nested" / "math_test.fw").write_text(
            "import testing\nfunction test_bad() returns void\n    testing.assert_equal(2 * 2, 5, \"product\")\nend\n"
            "function test_good() returns void\n    testing.assert(true)\nend\n",
            encoding="utf-8",
        )
        result = self.command("--test", tests)
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("  ok   test_add", result.stdout)
        self.assertIn("  FAIL test_bad: assertion failed: product: expected 5, got 4", result.stdout)
        self.assertIn("  ok   test_good", result.stdout)
        self.assertIn("2 test file(s), 1 failed", result.stdout)
        self.assertEqual(self.command("--test", tests / "test_ok.fw").returncode, 0)

        messy = self.root / "messy.fw"
        messy.write_text(
            "class P\n  int x = 0\n      function get() returns int\nreturn this.x\n end\nend\n"
            "function main\nvar xs = [1,\n2]\nif true do\nprint xs\n  else do\nprint 0\nend\n"
            "xs.each(function(int x)\nprint x\n    end)\nvar s = \"a  \n   b\"\nend   \n",
            encoding="utf-8",
        )
        expected = (
            "class P\n    int x = 0\n    function get() returns int\n        return this.x\n    end\nend\n"
            "function main\n    var xs = [1,\n        2]\n    if true do\n        print xs\n    else do\n        print 0\n    end\n"
            "    xs.each(function(int x)\n        print x\n    end)\n    var s = \"a  \n   b\"\nend\n"
        )
        self.assertEqual(self.command("--format", "--check", messy).returncode, 1)
        self.assertEqual(self.command("--format", messy).returncode, 0)
        self.assertEqual(messy.read_text(encoding="utf-8"), expected)
        self.assertEqual(self.command("--format", "--check", messy).returncode, 0)
        self.assertEqual(self.command("--format", "--check", messy).returncode, 0)
        # `run` bodies open no block; an `if ... run` chain continues with `else ... run`.
        messy.write_text(
            "if true do\nif a run f()\n# note\nelse if b run g()\nelse run h()\n"
            "for i in xs run f(i)\nwhile c run g()\nwhen d run h()\nf()\nend\n",
            encoding="utf-8",
        )
        self.assertEqual(self.command("--format", messy).returncode, 0)
        self.assertEqual(
            messy.read_text(encoding="utf-8"),
            "if true do\n    if a run f()\n    # note\n    else if b run g()\n    else run h()\n"
            "    for i in xs run f(i)\n    while c run g()\n    when d run h()\n    f()\nend\n",
        )
        # `unless` opens blocks like `if`; a match expression opens its cases unless it ends on
        # its line.
        messy.write_text(
            "unless a do\nf()\nelse do\ng()\nend\nunless b run g()\nelse run h()\n"
            "string s = match x\ncase 1 => \"a\"\nelse => \"b\"\nend\n"
            "print match x case 1 => 2 else => 3 end\nf()\n",
            encoding="utf-8",
        )
        self.assertEqual(self.command("--format", messy).returncode, 0)
        self.assertEqual(
            messy.read_text(encoding="utf-8"),
            "unless a do\n    f()\nelse do\n    g()\nend\nunless b run g()\nelse run h()\n"
            "string s = match x\n    case 1 => \"a\"\n    else => \"b\"\nend\n"
            "print match x case 1 => 2 else => 3 end\nf()\n",
        )
        # A line opening with a delimiter is not a continuation line.
        messy.write_text("print 1\n[int, int] p = [1, 2]\n(print)(p)\n", encoding="utf-8")
        self.assertEqual(self.command("--format", "--check", messy).returncode, 0)

        # Commands are flags; short ones combine.
        self.source.write_text("print 6 * 7\n", encoding="utf-8")
        for flag in ("-r", "--run"):
            result = self.command(flag, self.source)
            self.assertEqual((result.returncode, result.stdout), (0, "42\n"), result.stderr)
        result = self.command(self.source, "-r")
        self.assertEqual((result.returncode, result.stdout), (0, "42\n"), result.stderr)
        self.assertEqual(self.command("-c", self.source).returncode, 0)
        for flag in ("-v", "--version"):
            self.assertTrue(self.command(flag).stdout.startswith("Flywheel "), flag)
        for flag in ("-h", "--help"):
            result = self.command(flag)
            self.assertEqual(result.returncode, 0, flag)
            self.assertIn("-f, --format", result.stdout)
        result = self.command(self.source, "-vr")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(result.stdout.startswith("Flywheel ") and result.stdout.endswith("\n42\n"), result.stdout)
        result = self.command("-bc", self.source)
        self.assertEqual(result.returncode, 2)
        self.assertIn("--build and --check cannot be combined", result.stderr)
        result = self.command("build", self.source)
        self.assertEqual(result.returncode, 2)
        self.assertIn("use `flywheel --build`", result.stderr)
        self.assertEqual(self.command("-q", self.source).returncode, 2)
        built = self.root / ("built.exe" if os.name == "nt" else "built")
        self.assertEqual(self.command("--built", self.source, "-O2g", "-o", built).returncode, 0)
        self.assertEqual(subprocess.run([str(built)], capture_output=True, text=True).stdout, "42\n")
        # Test mode runs a file's tests before the program's own top-level return.
        self.source.write_text("function test_one() returns void\n    assert 1 == 1\nend\nprint \"body\"\nreturn 3\n", encoding="utf-8")
        result = self.command("-rt", "-x", self.source.read_text(encoding="utf-8"))
        self.assertEqual((result.returncode, result.stdout), (3, "body\n  ok   test_one\n"), result.stderr)

        self.source.write_text("function f() returns int\n    return 1\nend\nprint f()", encoding="utf-8")
        result = self.command("--check", "-g", self.source, "--emit-ir", self.root / "debug.ll")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("!DISubprogram(name: \"f\"", (self.root / "debug.ll").read_text())

        server = subprocess.Popen(
            [COMPILER, "--lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, cwd=self.root
        )
        self.addCleanup(server.kill)

        def send(message):
            body = json.dumps(message).encode()
            server.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
            server.stdin.flush()

        def receive():
            length = 0
            while True:
                line = server.stdout.readline().strip()
                if not line:
                    break
                if line.startswith(b"Content-Length:"):
                    length = int(line.split(b":")[1])
            return json.loads(server.stdout.read(length))

        uri = self.source.resolve().as_uri()
        send({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
        self.assertTrue(receive()["result"]["capabilities"]["documentFormattingProvider"])
        send({"jsonrpc": "2.0", "method": "textDocument/didOpen",
              "params": {"textDocument": {"uri": uri, "text": 'int x = "no"\n'}}})
        diagnostics = receive()["params"]["diagnostics"]
        self.assertEqual(diagnostics[0]["range"]["start"], {"line": 0, "character": 8})
        self.assertIn("cannot convert string", diagnostics[0]["message"])
        send({"jsonrpc": "2.0", "method": "textDocument/didChange",
              "params": {"textDocument": {"uri": uri}, "contentChanges": [{"text": "function f\nprint 1\nend\n"}]}})
        self.assertEqual(receive()["params"]["diagnostics"], [])
        send({"jsonrpc": "2.0", "id": 2, "method": "textDocument/formatting",
              "params": {"textDocument": {"uri": uri}, "options": {}}})
        self.assertEqual(receive()["result"][0]["newText"], "function f\n    print 1\nend\n")
        send({"jsonrpc": "2.0", "id": 3, "method": "shutdown"})
        receive()
        send({"jsonrpc": "2.0", "method": "exit"})
        self.assertEqual(server.wait(timeout=10), 0)

    def test_web_workers(self):
        import threading
        import time
        import urllib.request

        source = """import web
import time
function slow() returns string
    time.sleep(0.4)
    return "slow"
end
function boom() returns string
    throw RuntimeError("worker failure")
end
web.workers(4)
print web.serve("/slow", slow, 0)
print web.serve("/boom", boom, 0)
"""
        process, lines = self.start_url_server(source, "-O0")
        slow = lines.get(timeout=30)
        boom = lines.get(timeout=10)
        results = []
        threads = [
            threading.Thread(target=lambda: results.append(urllib.request.urlopen(slow, timeout=10).read()))
            for _ in range(3)
        ]
        start = time.monotonic()
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
        self.assertEqual(results, [b"slow"] * 3)
        self.assertLess(time.monotonic() - start, 1.1)
        with self.assertRaises(Exception):
            urllib.request.urlopen(boom, timeout=10).read()
        self.assertEqual(process.wait(timeout=10), 1)
        self.assertIn("worker failure", process.stderr.read())

    def test_web_serve_returns_url(self):
        import http.client
        import queue
        import urllib.parse

        source = 'import web\nimport html.*\nfunction page returns element\n    return <p>{url}</p>\nend\nstring url = web.serve "/hello", page, 0\nprint url\nprint typeof(url)\n'
        for opt, route, expected_path in [
            ("-O0", "/hello", "/hello"),
            ("-O3", "/hello", "/hello"),
            ("-O3", "/café room", "/caf%C3%A9%20room"),
        ]:
            with self.subTest(optimization=opt, route=route):
                process, lines = self.start_url_server(
                    source.replace('"/hello"', '"' + route + '"'), opt
                )
                try:
                    url = lines.get(timeout=10)
                    self.assertIsNotNone(url)
                    self.assertEqual(lines.get(timeout=10), "string")
                except queue.Empty:
                    self.fail(
                        "serve did not return and print its URL before handling requests"
                    )
                address = urllib.parse.urlsplit(url)
                self.assertEqual(address.scheme, "http")
                self.assertEqual(address.hostname, "127.0.0.1")
                self.assertEqual(address.path, expected_path)
                self.assertGreater(address.port, 0)
                for _ in range(3):
                    connection = http.client.HTTPConnection(
                        address.hostname, address.port, timeout=2
                    )
                    connection.request("GET", address.path)
                    response = connection.getresponse()
                    self.assertEqual(response.status, 200)
                    self.assertEqual(response.read().decode(), "<p>" + url + "</p>")
                    connection.close()
                process.terminate()
                process.wait(timeout=10)

    def test_web_serve_temporary_route_and_wait(self):
        import http.client
        import urllib.parse

        source = 'import web\nimport html.*\nfunction page returns element\n    try\n        web.wait()\n    catch RuntimeError error\n        return <p>recovered</p>\n    end\n    return <p>bad</p>\nend\nfunction start returns string\n    string route = "/temporary"\n    return web.serve(route, page, 0)\nend\nprint start()\nweb.wait()\n'
        process, lines = self.start_url_server(source, "-O3")
        url = lines.get(timeout=10)
        self.assertIsNotNone(url)
        address = urllib.parse.urlsplit(url)
        for _ in range(2):
            connection = http.client.HTTPConnection(
                address.hostname, address.port, timeout=2
            )
            connection.request("GET", address.path)
            response = connection.getresponse()
            self.assertEqual(response.status, 200)
            self.assertEqual(response.read(), b"<p>recovered</p>")
            connection.close()
        process.terminate()
        process.wait(timeout=10)

    def test_web_multiple_returned_urls(self):
        import http.client
        import urllib.parse

        source = 'import web\nimport html.*\nfunction first returns element\n    return <p>first</p>\nend\nfunction second returns element\n    return <p>second</p>\nend\nprint web.serve("/", first, 0)\nprint web.serve("/second", second, 0)\n'
        process, lines = self.start_url_server(source, "-O3")
        for expected in (b"<p>first</p>", b"<p>second</p>"):
            url = lines.get(timeout=10)
            self.assertIsNotNone(url)
            address = urllib.parse.urlsplit(url)
            connection = http.client.HTTPConnection(
                address.hostname, address.port, timeout=2
            )
            connection.request("GET", address.path)
            response = connection.getresponse()
            self.assertEqual(response.status, 200)
            self.assertEqual(response.read(), expected)
            connection.close()
        process.terminate()
        process.wait(timeout=10)

    def test_web_routing_requests_and_static(self):
        import http.client
        import socket
        import urllib.parse

        public = self.root / "public"
        (public / "css").mkdir(parents=True)
        (public / "css" / "app.css").write_text("body{color:red}", encoding="utf-8")
        (public / "index.html").write_text("<p>index</p>", encoding="utf-8")
        (self.root / "secret.txt").write_text("secret", encoding="utf-8")
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        source = f"""import web
import html.*

map<string, string> users = {{"1": "Ann", "2": "Bo"}}

function home returns element
    return <h1>Home</h1>
end
function user(web.request req) returns web.response
    var id = req.params["id"]
    if id in users do
        return web.html(<p>User {{users[id]}}</p>)
    end
    return web.text("no user " + id, 404)
end
function create(web.request req) returns web.response
    users[req.form["id"]] = req.form["name"]
    return web.redirect("/users/" + req.form["id"], 303)
end
web.serve("/", home, {port})
web.serve("/users/:id", user, {port})
web.route("POST", "/users", create, {port})
web.serve("/api/echo", function(web.request req) returns web.response
    var r = web.json("{{{{\\"q\\":\\"" + req.query["q"] + "\\",\\"agent\\":\\"" + req.headers["x-test"] + "\\"}}}}")
    r.headers["x-powered-by"] = "flywheel"
    return r
end, {port})
web.serve("/hello", function(web.request req) => "hi " + req.method, {port})
print web.static("/assets", "public", {port})
"""
        process, lines = self.start_url_server(source, "-O3")
        url = lines.get(timeout=10)
        self.assertEqual(url, f"http://127.0.0.1:{port}/assets/")

        def fetch(method, path, body=None, headers=None):
            connection = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
            connection.request(method, path, body=body, headers=headers or {})
            response = connection.getresponse()
            data = response.read()
            connection.close()
            return response, data

        response, data = fetch("GET", "/")
        self.assertEqual((response.status, data), (200, b"<h1>Home</h1>"))
        response, data = fetch("GET", "/users/2")
        self.assertEqual((response.status, data), (200, b"<p>User Bo</p>"))
        self.assertEqual(response.getheader("Content-Type"), "text/html; charset=utf-8")
        response, data = fetch("GET", "/users/9")
        self.assertEqual((response.status, data), (404, b"no user 9"))
        self.assertEqual(response.getheader("Content-Type"), "text/plain; charset=utf-8")

        form = urllib.parse.urlencode({"id": "3", "name": "Cy Dé"})
        response, data = fetch(
            "POST",
            "/users",
            form,
            {"Content-Type": "application/x-www-form-urlencoded"},
        )
        self.assertEqual(response.status, 303)
        self.assertEqual(response.getheader("Location"), "/users/3")
        response, data = fetch("GET", "/users/3")
        self.assertEqual(data.decode(), "<p>User Cy Dé</p>")

        response, data = fetch("GET", "/api/echo?q=a%20b", headers={"X-Test": "yes"})
        self.assertEqual(response.status, 200)
        self.assertEqual(response.getheader("Content-Type"), "application/json")
        self.assertEqual(response.getheader("x-powered-by"), "flywheel")
        self.assertEqual(data, b'{"q":"a b","agent":"yes"}')

        response, data = fetch("DELETE", "/users")
        self.assertEqual(response.status, 405)
        self.assertEqual(response.getheader("Allow"), "POST")
        response, data = fetch("GET", "/hello")
        self.assertEqual(data, b"hi GET")
        response, data = fetch("HEAD", "/hello")
        self.assertEqual((response.status, data), (200, b""))
        response, data = fetch("PUT", "/hello")
        self.assertEqual(response.status, 405)

        response, data = fetch("GET", "/assets/css/app.css")
        self.assertEqual((response.status, data), (200, b"body{color:red}"))
        self.assertEqual(response.getheader("Content-Type"), "text/css; charset=utf-8")
        response, data = fetch("GET", "/assets/")
        self.assertEqual(data, b"<p>index</p>")
        for escape in ("/assets/../secret.txt", "/assets/%2e%2e/secret.txt"):
            response, data = fetch("GET", escape)
            self.assertEqual(response.status, 404, escape)
        response, data = fetch("GET", "/missing")
        self.assertEqual(response.status, 404)

    def test_web_startup_failure(self):
        import socket

        with socket.socket() as occupied:
            occupied.bind(("127.0.0.1", 0))
            occupied.listen()
            port = occupied.getsockname()[1]
            self.source.write_text(
                'import web\nimport html.*\nfunction page returns element\nreturn <p>unused</p>\nend\nprint web.serve("/",page,'
                + str(port)
                + ")",
                encoding="utf-8",
            )
            result = self.command("--run", self.source)
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(result.stdout, "")
            self.assertRegex(result.stderr, "cannot (bind|listen)")

    def test_canonical_demo(self):
        import http.client
        import json
        import socket
        import time

        original = (
            Path(__file__).resolve().parents[1] / "examples/demo.fly"
        ).read_text(encoding="utf-8")
        for user in (None, {"name": "Alice & Bob", "age": 31}):
            with self.subTest(user=user):
                with socket.socket() as probe:
                    probe.bind(("127.0.0.1", 0))
                    port = probe.getsockname()[1]
                self.source.write_text(
                    original.replace(
                        "const int PORT = 8000", f"const int PORT = {port}"
                    ),
                    encoding="utf-8",
                )
                if user:
                    (self.root / "user.json").write_text(
                        json.dumps(user), encoding="utf-8"
                    )
                exe = self.root / ("demo.exe" if os.name == "nt" else "demo")
                result = self.command("--build", self.source, "-O3", "-o", exe)
                self.assertEqual(result.returncode, 0, result.stderr)
                process = subprocess.Popen(
                    [str(exe)],
                    cwd=self.root,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                )
                try:
                    deadline = time.monotonic() + 10
                    while True:
                        try:
                            connection = http.client.HTTPConnection(
                                "127.0.0.1", port, timeout=1
                            )
                            connection.request("GET", "/")
                            response = connection.getresponse()
                            break
                        except OSError:
                            if process.poll() is not None:
                                self.fail(process.stderr.read().decode())
                            if time.monotonic() > deadline:
                                raise
                            time.sleep(0.02)
                    body = response.read().decode("utf-8")
                    connection.close()
                    self.assertEqual(response.status, 200)
                    self.assertIn("<title>Flywheel Demo</title>", body)
                    self.assertIn(
                        "<h1>Alice &amp; Bob</h1>" if user else "<h1>danny</h1>", body
                    )
                    self.assertIn("Age: 31" if user else "Age: 15", body)
                    self.assertIn("Welcome!", body)
                    self.assertIn("This is a title card", body)
                finally:
                    process.terminate()
                    process.communicate(timeout=10)

    def test_ir_and_check(self):
        self.source.write_text('print "native"', encoding="utf-8")
        ir = self.root / "program.ll"
        result = self.command("--check", self.source, "--emit-ir", ir)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("define i32 @main(i32 %0, ptr %1)", ir.read_text())
        self.assertFalse((self.root / "case").exists())

    def test_beta3_tooling(self):
        # Test fixtures, expected errors, and coverage.
        suite = self.root / "fixtures"
        suite.mkdir()
        (suite / "shapes.fw").write_text(
            "function area(int w, int h) returns int\n    if w < 0 do\n"
            "        throw ValueError(\"negative\")\n    end\n    return w * h\nend\n",
            encoding="utf-8",
        )
        (suite / "test_shapes.fw").write_text(
            "import testing\nimport shapes\nint[] log = []\nfunction setup\n    log.push(1)\nend\n"
            "function teardown\n    log.push(2)\nend\nfunction test_area\n    testing.assert_equal(shapes.area(2, 3), 6)\nend\n"
            "function test_error\n    var e = testing.expect_error(ValueError, function() => shapes.area(-1, 1))\n"
            "    testing.assert_equal(e.message, \"negative\")\nend\n"
            "function test_missing_error\n    testing.expect_error(ValueError, function() => shapes.area(1, 1))\nend\n"
            "function teardown_all\n    print \"log\", log\nend\n",
            encoding="utf-8",
        )
        result = self.command("--test", suite / "test_shapes.fw", "--coverage")
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("  ok   test_area", result.stdout)
        self.assertIn("  ok   test_error", result.stdout)
        self.assertIn("  FAIL test_missing_error: expected ValueError, but nothing was raised", result.stdout)
        self.assertIn("log [1, 2, 1, 2, 1, 2]", result.stdout)
        self.assertIn("shapes.fw  3/3 lines (100%)", result.stdout)
        self.assertIn("DA:3,1", (self.root / "coverage.lcov").read_text())

        # The race detector stops on unsynchronized access and accepts synchronized code.
        self.source.write_text(
            "import thread\nint counter = 0\nfunction bump\n    for i in 0..<200 do\n        counter += 1\n    end\nend\n"
            "var a = thread.spawn(bump)\nvar b = thread.spawn(bump)\na.join()\nb.join()\n",
            encoding="utf-8",
        )
        result = self.command("--run", "--race", self.source)
        self.assertEqual(result.returncode, 66)
        self.assertIn("data race on global variable 'counter'", result.stderr)
        self.source.write_text(
            "import thread\nint[] xs = []\nvar lock = thread.mutex()\nfunction add\n    for i in 0..<100 do\n"
            "        lock.lock()\n        xs.push(i)\n        lock.unlock()\n    end\nend\n"
            "var a = thread.spawn(add)\nvar b = thread.spawn(add)\na.join()\nb.join()\nxs.push(0)\nprint xs.length\n",
            encoding="utf-8",
        )
        result = self.command("--run", "--race", self.source)
        self.assertEqual((result.returncode, result.stdout), (0, "201\n"), result.stderr)

        # Installed packages: the nearest .flywheel-modules (directories or .link files), then
        # the installation-wide modules directory. Pulley installs them; flywheel only reads them.
        app = self.root / "app"
        (app / "src").mkdir(parents=True)
        modules = app / ".flywheel-modules"
        (modules / "geometry").mkdir(parents=True)
        (modules / "geometry" / "pulley.toml").write_text('[package]\nname = "geometry"\nmain = "geo.fw"\n', encoding="utf-8")
        (modules / "geometry" / "geo.fw").write_text("function double_it(int n) returns int\n    return n * 2\nend\n", encoding="utf-8")
        (modules / "geometry" / "extra.fw").write_text("function triple(int n) returns int\n    return n * 3\nend\n", encoding="utf-8")
        linked = self.root / "linked"
        linked.mkdir()
        (linked / "linked.fw").write_text('function hi returns string\n    return "linked"\nend\n', encoding="utf-8")
        (modules / "linked.link").write_text(str(linked) + "\n", encoding="utf-8")
        home = self.root / "flywheel-home"
        (home / "modules" / "shared").mkdir(parents=True)
        (home / "modules" / "shared" / "shared.fw").write_text("function g returns int\n    return 7\nend\n", encoding="utf-8")
        (app / "src" / "app.fw").write_text(
            "import geometry\nimport geometry.extra\nimport linked\nimport shared\n"
            "print geometry.double_it(4), extra.triple(2), linked.hi(), shared.g()\n", encoding="utf-8")
        result = subprocess.run([COMPILER, "--run", app / "src" / "app.fw"], cwd=self.root, capture_output=True,
                                text=True, timeout=60, env=dict(os.environ, FLYWHEEL_HOME=str(home)))
        self.assertEqual((result.returncode, result.stdout), (0, "8 6 linked 7\n"), result.stderr)
        # A nested project with its own .flywheel-modules still sees the enclosing project's
        # packages (the nearest directory wins a name), and a package resolves its imports from
        # the directories around itself, so its own .flywheel-modules works too.
        nested = app / "tool"
        (nested / ".flywheel-modules" / "geometry").mkdir(parents=True)
        (nested / ".flywheel-modules" / "geometry" / "geometry.fw").write_text(
            "function double_it(int n) returns int\n    return n * 20\nend\n", encoding="utf-8")
        (modules / "vendor" / ".flywheel-modules" / "inner").mkdir(parents=True)
        (modules / "vendor" / "vendor.fw").write_text(
            "import inner\nfunction v returns int\n    return inner.i() + 1\nend\n", encoding="utf-8")
        (modules / "vendor" / ".flywheel-modules" / "inner" / "inner.fw").write_text(
            "function i returns int\n    return 40\nend\n", encoding="utf-8")
        (nested / "tool.fw").write_text(
            "import geometry\nimport linked\nimport vendor\nprint geometry.double_it(1), linked.hi(), vendor.v()\n",
            encoding="utf-8")
        result = subprocess.run([COMPILER, "--run", nested / "tool.fw"], cwd=self.root, capture_output=True,
                                text=True, timeout=60)
        self.assertEqual((result.returncode, result.stdout), (0, "20 linked 41\n"), result.stderr)
        (nested / "missing.fw").write_text("import nowhere\n", encoding="utf-8")
        result = subprocess.run([COMPILER, "--check", nested / "missing.fw"], cwd=self.root, capture_output=True,
                                text=True, timeout=60)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(str(nested / ".flywheel-modules") + ", " + str(modules), result.stderr)
        result = self.command("get")
        self.assertEqual(result.returncode, 2)
        self.assertIn("managed by Pulley", result.stderr)

        # Documentation from comments.
        (self.root / "lib.fw").write_text(
            "# Helpers.\n\n# Adds `n`.\nfunction add(int n) returns int\n    return n + 1\nend\n"
            "private function hidden\n    print 1\nend\n",
            encoding="utf-8",
        )
        result = self.command("--doc", self.root / "lib.fw", "-o", self.root / "lib.html")
        self.assertEqual(result.returncode, 0, result.stderr)
        page = (self.root / "lib.html").read_text()
        self.assertIn("<p>Adds <code>n</code>.</p>", page)
        self.assertNotIn("hidden", page)

        # The REPL keeps declarations and earlier statements.
        repl = subprocess.run([COMPILER, "--repl"], input="var x = 4\nfunction sq(int n) returns int\n"
                              "    return n * n\nend\nsq(x)\nx = 5\nsq(x)\n", cwd=self.root,
                              capture_output=True, text=True, timeout=60)
        self.assertEqual(repl.returncode, 0, repl.stderr)
        self.assertIn("16\n", repl.stdout)
        self.assertIn("25\n", repl.stdout)

        # Debug builds describe locals.
        self.source.write_text("function f(int n) returns int\n    var total = n * 2\n    return total\nend\nprint f(1)\n",
                               encoding="utf-8")
        result = self.command("--check", "-g", self.source, "--emit-ir", self.root / "debug.ll")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('!DILocalVariable(name: "total"', (self.root / "debug.ll").read_text())

    def test_language_server_navigation(self):
        (self.root / "geo.fw").write_text(
            "# Area of a rectangle.\nfunction area(int w, int h) returns int\n    return w * h\nend\n"
            "class Point\n    int x\n    function norm returns int\n        return this.x * this.x\n    end\nend\n",
            encoding="utf-8",
        )
        main = self.root / "main.fw"
        text = ("import geo\nvar total = geo.area(2, 3)\nvar p = geo.Point(1)\n"
                "function twice(int value) returns int\n    return value * 2\nend\nprint total, p.norm(), \"{total}\"\n")
        main.write_text(text, encoding="utf-8")
        server = subprocess.Popen([COMPILER, "--lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, cwd=self.root)
        self.addCleanup(server.kill)

        def send(message):
            body = json.dumps(message).encode()
            server.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
            server.stdin.flush()

        def receive():
            length = 0
            while True:
                line = server.stdout.readline().strip()
                if not line:
                    break
                if line.startswith(b"Content-Length:"):
                    length = int(line.split(b":")[1])
            return json.loads(server.stdout.read(length))

        def request(id_, method, params):
            send({"jsonrpc": "2.0", "id": id_, "method": method, "params": params})
            while True:
                message = receive()
                if message.get("id") == id_:
                    return message.get("result")

        uri = main.resolve().as_uri()
        capabilities = request(1, "initialize", {})["capabilities"]
        for provider in ("hoverProvider", "definitionProvider", "referencesProvider", "renameProvider"):
            self.assertTrue(capabilities[provider])
        send({"jsonrpc": "2.0", "method": "textDocument/didOpen", "params": {"textDocument": {"uri": uri, "text": text}}})
        self.assertEqual(receive()["params"]["diagnostics"], [])

        def at(line, character):
            return {"textDocument": {"uri": uri}, "position": {"line": line, "character": character}}

        definition = request(2, "textDocument/definition", at(1, 17))
        self.assertTrue(definition["uri"].endswith("geo.fw"))
        self.assertEqual(definition["range"]["start"], {"line": 1, "character": 9})
        hover = request(3, "textDocument/hover", at(1, 17))["contents"]["value"]
        self.assertIn("function area(int w, int h) returns int", hover)
        self.assertIn("Area of a rectangle.", hover)
        references = request(4, "textDocument/references", at(1, 5))
        self.assertEqual([r["range"]["start"]["line"] for r in references], [1, 6, 6])
        edit = request(5, "textDocument/rename", {**at(3, 20), "newName": "amount"})
        self.assertEqual(len(edit["changes"][uri]), 2)
        labels = [item["label"] for item in request(6, "textDocument/completion", at(1, 16))["items"]]
        self.assertEqual(labels, ["area", "Point"])
        symbols = [s["name"] for s in request(7, "textDocument/documentSymbol", {"textDocument": {"uri": uri}})]
        self.assertEqual(symbols, ["total", "p", "twice"])
        request(8, "shutdown", None)

    def test_directory_source(self):
        app = self.root / "app"
        (app / "empty").mkdir(parents=True)
        (app / "helper.fw").write_text('function greet(string n) returns string\n    return "hi {n}"\nend\n', encoding="utf-8")
        (app / "source.fw").write_text('import helper\nimport os\nprint helper.greet("dir"), os.args()\n', encoding="utf-8")
        result = self.command("app", "a", "b")
        self.assertEqual((result.returncode, result.stdout), (0, 'hi dir ["a", "b"]\n'), result.stderr)
        result = self.command("--run", "app/", "--", "x")
        self.assertEqual((result.returncode, result.stdout), (0, 'hi dir ["x"]\n'), result.stderr)
        result = self.command("--check", "app")
        self.assertEqual(result.returncode, 0, result.stderr)
        result = self.command("--build", "app/")
        self.assertEqual(result.returncode, 0, result.stderr)
        built = subprocess.run([str(app / ("app.exe" if os.name == "nt" else "app"))], capture_output=True, text=True, check=False, timeout=45)
        self.assertEqual(built.stdout, 'hi dir []\n', built.stderr)
        result = self.command("app/empty")
        self.assertEqual(result.returncode, 2)
        self.assertIn("is a directory without a source.fw entry point", result.stderr)

    def test_format_braces(self):
        messy = 'function f(int a,\nint b) returns int {\nif a > 1 and\nb > 2 {\nprint 1\n# note\n}\nelse {\nprint 2 }\n[1, 2].each(function(int x) {\nprint x\n})\napply(\n1,\nfunction(int x) {\nprint x\n}\n)\ntry {\na()\n} catch Error e {\nb()\n} finally {\nc()\n}\nmatch a {\ncase 1 {\nprint 1\n}\ncase 2 do\nprint 2\nelse {\nvar m = {\n1: 2\n}\n}\n}\nif\na == 1\ndo\nprint 3\nelse if\na == 2\n{\nprint 4\n}\nreturn 1\n}\nclass A\n{\nint x\nfunction g { print 1 }\n}\n'
        tidy = 'function f(int a,\n        int b) returns int {\n    if a > 1 and\n        b > 2 {\n        print 1\n        # note\n    }\n    else {\n        print 2 }\n    [1, 2].each(function(int x) {\n        print x\n    })\n    apply(\n        1,\n        function(int x) {\n            print x\n        }\n    )\n    try {\n        a()\n    } catch Error e {\n        b()\n    } finally {\n        c()\n    }\n    match a {\n        case 1 {\n            print 1\n        }\n        case 2 do\n            print 2\n        else {\n            var m = {\n                1: 2\n            }\n        }\n    }\n    if\n    a == 1\n    do\n        print 3\n    else if\n    a == 2\n    {\n        print 4\n    }\n    return 1\n}\nclass A\n{\n    int x\n    function g { print 1 }\n}\n'
        self.source.write_text(messy, encoding="utf-8")
        for _ in range(2):  # formatting again changes nothing
            result = self.command("--format", self.source)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(self.source.read_text(encoding="utf-8"), tidy)

    def test_beta8_commands(self):
        calc = 'import os\nvar total = 0\nfor a in os.args() do\n    total += int(a)\nend\nreturn {"sum": total, "count": os.args().length}\n'
        (self.root / "calc.fw").write_text(calc, encoding="utf-8")
        result = self.command("--export", "calc.fw", "sum.json", "1", "2", "3")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads((self.root / "sum.json").read_text()), {"sum": 6, "count": 3})
        result = self.command("--export", "-x", 'import html.*\nreturn <p>a &amp; b</p>', "page.html")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((self.root / "page.html").read_text(), "<p>a &amp; b</p>")
        result = self.command("--export", "-x", 'print "x"', "none.txt")
        self.assertEqual(result.returncode, 1)
        self.assertIn("returned no value", result.stderr)
        result = self.command("--debug", "calc.fw", "--", "4", "5")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertRegex(result.stderr, r'^\[debug\] returned map<string,int> \{"sum":9,"count":2\} in [0-9.]+ (us|ms|s)\n$')
        result = self.command("--debug", "-x", 'throw "Oops" with "bad"')
        self.assertEqual(result.returncode, 1)
        self.assertIn("Oops: bad", result.stderr)
        self.assertIn("[debug] no return value, exit status 1 in", result.stderr)
        result = self.command("--run", "--source", 'print "from source", 6 * 7')
        self.assertEqual((result.returncode, result.stdout), (0, "from source 42\n"), result.stderr)
        result = self.command("--run", "-x", "print x")
        self.assertIn("<source>:1:7: error:", result.stderr)
        # Sources and imports named by file:// URL and path strings.
        lib = self.root / "lib"
        lib.mkdir()
        (lib / "util.fw").write_text("function twice(int n) returns int\n    return n * 2\nend\n", encoding="utf-8")
        (self.root / "main.fw").write_text('import "lib/util.fw"\nimport "lib/util" as again\nprint util.twice(21), again.twice(1)\nreturn 7\n', encoding="utf-8")
        result = self.command("--run", (self.root / "main.fw").as_uri())
        self.assertEqual((result.returncode, result.stdout), (7, "42 2\n"), result.stderr)
        result = self.command("--run", "ws://example.invalid/x.fw")
        self.assertIn("message streams, not files", result.stderr)
        # The flywheel module runs other files and returns their top-level values.
        (self.root / "noreturn.fw").write_text('print "side effect"\n', encoding="utf-8")
        (self.root / "broken.fw").write_text("print undefined_thing\n", encoding="utf-8")
        caller = (
            'import flywheel\nimport json\nvar r = flywheel.run("calc.fw", ["10", "20"])\n'
            'print json.as_int(r["sum"]), flywheel.run("noreturn.fw")\n'
            'print flywheel.export("calc.fw", "out.json", ["5"])["sum"]\n'
            'try\n    flywheel.run("broken.fw")\ncatch ProcessError e\n    print "failed"\nend\nprint "still running"\n'
        )
        self.source.write_text(caller, encoding="utf-8")
        result = self.command("--run", self.source)
        self.assertEqual(result.stdout, "side effect\n30 null\n5\nfailed\nstill running\n", result.stderr)
        self.assertEqual(json.loads((self.root / "out.json").read_text()), {"sum": 5, "count": 1})

    def test_built_program_locates_itself(self):
        # --build finds __file__ and __dir__ from the executable at run time, so a moved
        # executable reports where it is now; imports keep their place relative to it.
        project = self.root / "project"
        (project / "lib").mkdir(parents=True)
        (project / "lib" / "util.fw").write_text(
            'public function where() returns string\n    return "{__file__}|{__dir__}"\nend\n',
            encoding="utf-8")
        main = project / "main.fw"
        main.write_text('import "lib/util.fw"\nprint __file__\nprint __dir__\nprint util.where()\n',
                        encoding="utf-8")
        result = self.command("--run", main)
        here = main.resolve()
        self.assertEqual(result.stdout.splitlines(),
                         [here.as_posix(), here.parent.as_posix(),
                          f"{(here.parent / 'lib/util.fw').as_posix()}|{(here.parent / 'lib').as_posix()}"],
                         result.stderr)
        name = "app.exe" if os.name == "nt" else "app"
        result = self.command("--build", main, "-o", project / name)
        self.assertEqual(result.returncode, 0, result.stderr)
        moved = self.root / "moved"
        moved.mkdir()
        shutil.move(str(project / name), str(moved / name))
        exe = (moved / name).resolve()
        result = subprocess.run([str(exe)], cwd=tempfile.gettempdir(), capture_output=True,
                                text=True, encoding="utf-8", timeout=45)
        self.assertEqual(result.stdout.splitlines(),
                         [exe.as_posix(), exe.parent.as_posix(),
                          f"{(exe.parent / 'lib/util.fw').as_posix()}|{(exe.parent / 'lib').as_posix()}"],
                         result.stderr)

    def test_vecmath_and_reexports(self):
        self.source.write_text('import vecmath.*\nimport math\nvar a = vector3(1, 2, 3)\nprint a + vector3(1, 1, 1) * 2, 2 * a, a.cross(vector3(0, 1, 0)), a.dot(a)\nvar m = mat4.translation(vector3(10, 0, 0)) * mat4.rotation(vector3(0, 1, 0), 90)\nprint m.transform_point(vector3(1, 0, 0))\nvar inv = m.inverted()\nprint inv.transform_point(m.transform_point(a))\nprint (m * inv) == mat4()\nvar q = quat.from_axis_angle(vector3(0, 1, 0), 90)\nprint q.rotate(vector3(1, 0, 0)), q.to_matrix().transform_direction(vector3(1, 0, 0))\nprint q.slerp(quat(), 0.5).angle(), q.angle(), q.axis()\nprint quat.between(vector3(1, 0, 0), vector3(0, 0, 1)).rotate(vector3(1, 0, 0))\nvar p = mat4.perspective(60, 16 / 9.0, 0.1, 100) * mat4.look_at(vector3(0, 0, 5), vector3(0, 0, 0), vector3(0, 1, 0))\nprint p.transform_point(vector3(0, 0, 0)).z\nprint vector2(3, 4).length(), vector2.from_angle(90), m.at(0, 3), m.values().length\nprint mat4().determinant(), mat4.scaling(vector3(2, 3, 4)).determinant()\n', encoding="utf-8")
        result = subprocess.run([COMPILER, "--run", self.source], capture_output=True, text=True, timeout=180)
        # Rotations leave rounding noise near 1e-16 whose sign depends on the C library's sin and
        # cos (MSVC's differ from glibc's in the last bit); such values compare as 0.
        noise = lambda text: re.sub(r"-?\d\.\d+e-1[5-7]", "0", text)
        result.stdout = noise(result.stdout)
        self.assertEqual((result.returncode, result.stdout, result.stderr), (0, noise('<vector3 x=3 y=4 z=5> <vector3 x=2 y=4 z=6> <vector3 x=-3 y=0 z=1> 14\n<vector3 x=10 y=0 z=-1>\n<vector3 x=1 y=2 z=3>\ntrue\n<vector3 x=2.22044604925031e-16 y=0 z=-1> <vector3 x=2.22044604925031e-16 y=0 z=-1>\n45 90 <vector3 x=0 y=1 z=0>\n<vector3 x=2.22044604925031e-16 y=0 z=1>\n0.961961961961962\n5 <vector2 x=6.12323399573677e-17 y=1> 10 16\n1 24\n'), ""))
        # `public import name.*` makes a module's names part of the importing module's.
        (self.root / "shapes.fw").write_text("public import vecmath.*\nfunction turn() returns Quat\n"
                                            "    return quat.from_axis_angle(<vector3 0 1 0>, 90)\nend\n", encoding="utf-8")
        self.source.write_text("import shapes\nimport vecmath\nvecmath.Quat q = shapes.quat() * "
                               "shapes.turn()\nprint q.angle(), shapes.mat4().m0\n", encoding="utf-8")
        result = subprocess.run([COMPILER, "--run", self.source], capture_output=True, text=True, timeout=180)
        self.assertEqual((result.returncode, result.stdout), (0, "90 1\n"), result.stderr)
        (self.root / "shapes.fw").write_text("public import vecmath\n", encoding="utf-8")
        result = subprocess.run([COMPILER, "--check", self.source], capture_output=True, text=True, timeout=180)
        self.assertIn("write `public import vecmath.*`", result.stderr)

    def test_flat_arrays(self):
        # Arrays of structs and numbers are stored as one block and read in place; every other
        # operation (formatting, sorting, slicing, freezing, threads) still sees ordinary items.
        self.source.write_text("import thread\nenum Suit\n    Hearts\n    Spades\nend\nstruct V\n    double x\n    i32 n\n    bool on\nend\nV[] vs = []\nfor i in 0..<5 do\n    vs.push(V(double(i), i32(i * 2), i % 2 == 0))\nend\nvs[1].x = 9\nprint vs[1], vs.length, vs.pop(), vs.length\nprint V(0, 0, true) in vs, vs.index_of(V(9, 2, false))\nvar copy = vs[1..<3]\ncopy[0] = V(7, 7, true)\nprint copy, vs[1]\nvs.sort(function(V a, V b) returns bool\n    return a.x < b.x\nend)\nprint vs\ntry\n    print vs[10]\ncatch e\n    print e.name, e.message\nend\nvar frozen = [V(1, 1, true)].freeze()\ntry\n    frozen[0] = V(2, 2, false)\ncatch e\n    print e.name\nend\ntry\n    frozen.push(V(2, 2, false))\ncatch e\n    print e.name\nend\nprint frozen\nint[] ns = [3, 1, 2]\nns.sort()\nns.push(10)\nns[0] += 100\nprint ns, ns.pop(), 2 in ns\nbool[] bs = [true, false]\nbs[1] = true\nprint bs\nSuit[] suits = [Suit.Hearts, Suit.Spades]\nsuits[0] = Suit.Spades\nprint suits\nchar[] cs = ['a', 'é']\ncs.push('z')\nprint cs\nu8[] bytes = [255, 1]\nbytes[1] = 200\nprint bytes\nfloat[] fs = [float(1.5), float(2.25)]\nfs[0] = float(fs[0] * 2)\nprint fs\n# Threads: other threads read and write while the main thread does too.\nint[] shared = []\nfor i in 0..<1000 do\n    shared.push(i)\nend\nvar tasks = [thread.spawn(function() returns int\n    var t = 0\n    for i in 0..<1000 do\n        t += shared[i]\n        shared[i] = shared[i] + 1\n    end\n    return t\nend), thread.spawn(function() returns int\n    for i in 0..<100 do\n        shared.push(i)\n    end\n    return 0\nend)]\nfor t in tasks do\n    t.join()\nend\nprint shared.length, shared[0], shared[999]\nV[][] grid = [[V(1, 1, true)], []]\ngrid[1].push(V(2, 2, false))\nprint grid\n", encoding="utf-8")
        for level in ("-O0", "-O3"):
            result = subprocess.run([COMPILER, "--run", self.source, level], capture_output=True, text=True,
                                    timeout=180)
            self.assertEqual((result.returncode, result.stdout, result.stderr), (0, "V(x=9, n=2, on=false) 5 V(x=4, n=8, on=true) 4\ntrue 1\n[V(x=7, n=7, on=true), V(x=2, n=4, on=true)] V(x=9, n=2, on=false)\n[V(x=0, n=0, on=true), V(x=2, n=4, on=true), V(x=3, n=6, on=false), V(x=9, n=2, on=false)]\nIndexError index out of bounds\nValueError\nValueError\n[V(x=1, n=1, on=true)]\n[101, 2, 3] 10 true\n[true, true]\n[Spades, Spades]\n['a', 'é', 'z']\n[255, 200]\n[3, 2.25]\n1100 1 1000\n[[V(x=1, n=1, on=true)], [V(x=2, n=2, on=false)]]\n", ""))

    def test_native_structs_buffers_callbacks(self):
        # C structs by value (and Flywheel structs of the same layout), arrays passed by address
        # without copying (C writes into them), and closures as C function pointers. `step`
        # also names a C library function, which the module's own definition must win over.
        (self.root / "phys.c").write_text('#include <stddef.h>\n#include <stdint.h>\ntypedef struct { double x, y; } Vec2;\ntypedef struct { Vec2 position; Vec2 velocity; float mass; int32_t id; } Body;\nstruct Box { float m[4]; };\ntypedef void (*HitFn)(int64_t a, int64_t b, double impulse);\ntypedef double (*Field)(double x);\n\nVec2 vec_add(Vec2 a, Vec2 b) { Vec2 r = {a.x + b.x, a.y + b.y}; return r; }\ndouble vec_len2(const Vec2 v) { return v.x * v.x + v.y * v.y; }\nstruct Box box_scale(struct Box b, float k) { for (int i = 0; i < 4; i++) b.m[i] *= k; return b; }\ndouble sum(const double *values, size_t count) { double t = 0; for (size_t i = 0; i < count; i++) t += values[i]; return t; }\nvoid scale(float *values, int64_t count, double k) { for (int64_t i = 0; i < count; i++) values[i] *= (float)k; }\nvoid step(Body *bodies, int64_t count, double dt, HitFn hit) {\n    for (int64_t i = 0; i < count; i++) {\n        bodies[i].position.x += bodies[i].velocity.x * dt;\n        bodies[i].position.y += bodies[i].velocity.y * dt;\n        if (bodies[i].position.y < 0) { bodies[i].velocity.y = -bodies[i].velocity.y; hit(bodies[i].id, -1, bodies[i].mass); }\n    }\n}\ndouble integrate(Field f, double from, double to, int steps) {\n    double h = (to - from) / steps, t = 0;\n    for (int i = 0; i < steps; i++) t += f(from + (i + 0.5) * h) * h;\n    return t;\n}\nint apply(int (*op)(int, int), int a, int b) { return op(a, b); }\n', encoding="utf-8")
        self.source.write_text('import c phys\n\nstruct Point\n    double x\n    double y\nend\n\nvar a = phys.vec_add(phys.Vec2(1, 2), phys.Vec2(3, 4))\nprint a.x, a.y\nprint phys.vec_len2(Point(3, 4))           # a Flywheel struct of the same layout\nvar box = phys.box_scale(phys.Box(1, 2, 3, 4), 2)\nprint box.m0, box.m3\ndouble[] values = [1.5, 2.5, 3]\nprint phys.sum(values, values.length)\nfloat[] small = [1, 2, 3]\nphys.scale(small, small.length, 10)\nprint small\nphys.Body[] bodies = []\nfor i in 0..<3 do\n    bodies.push(phys.Body(phys.Vec2(0, 1), phys.Vec2(1, -2 * double(i + 1)), float(1.5), i32(i)))\nend\nvar hits = 0\nvar total = 0.0\nphys.step(bodies, bodies.length, 1, function(int x, int y, double impulse)\n    hits += 1\n    total += impulse\n    print "hit {x} {y}"\nend)\nprint hits, total, bodies[2].position.y, bodies[2].velocity.y\nfunction square(double x) returns double\n    return x * x\nend\nprint phys.integrate(square, 0, 3, 1000)\nprint phys.integrate(square, 0, 1, 1000)\nprint phys.apply(function(int p, int q) returns int\n    return p * 10 + q\nend, 4, 2)\n', encoding="utf-8")
        expected = ("4 6\n25\n2 8\n7\n[10, 20, 30]\nhit 0 -1\nhit 1 -1\nhit 2 -1\n3 4.5 -5 6\n"
                    "8.99999774999999\n0.33333325\n42\n")
        env = {**os.environ, "XDG_CACHE_HOME": str(self.root / "cache")}
        run = lambda *args: subprocess.run([COMPILER, *map(str, args)], cwd=self.root, capture_output=True,
                                           text=True, timeout=180, env=env)
        result = run("--run", self.source)
        self.assertEqual((result.returncode, result.stdout, result.stderr), (0, expected, ""))
        exe = self.root / ("phys.exe" if os.name == "nt" else "phys")
        result = run("--build", self.source, "-O3", "-o", exe)
        self.assertEqual(result.returncode, 0, result.stderr)
        result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
        self.assertEqual((result.returncode, result.stdout), (0, expected))
        wrong = self.root / "wrong.fw"
        wrong.write_text("import c phys\nint[] xs = [1, 2]\nprint phys.sum(xs, 2)\n", encoding="utf-8")
        result = run("--check", wrong)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("points to double values", result.stderr)
        self.assertIn("pass a double[]", result.stderr)
        wrong.write_text("import c phys\nstruct Three\n    double a\n    double b\n    double c\nend\n"
                         "print phys.vec_len2(Three(1, 2, 3))\n", encoding="utf-8")
        result = run("--check", wrong)
        self.assertIn("does not have the layout of", result.stderr)

    # `import <language>` of each language whose tools may be missing: the tools it needs, its
    # sources, a program, and what the program prints.
    NATIVE_LANGUAGES = {
        "swift": (['swiftc'], {
            "shapes.swift": r"""enum ShapeError: Error { case negative(Double) }
/* outer /* nested { */ still a comment */
let banner = "a \("nested \(1 + 1) }") {"
public func area(_ r: Double) throws -> Double {
    if r < 0 { throw ShapeError.negative(r) }
    return r * r * 3
}
func greet(name: String, times n: Int32 = 1) -> String { return String(repeating: "hi \(name) ", count: Int(n)) }
func even(_ n: Int) -> Bool { n % 2 == 0 }
func scale(_ xs: UnsafeMutablePointer<Double>, count: Int, by k: Double) { for i in 0..<count { xs[i] *= k } }
func check(_ n: UInt8) throws { if n > 9 { throw ShapeError.negative(Double(n)) } }
private func hidden(_ x: Int) -> Int { x }
func generic<T>(_ x: T) -> Int { 1 }
struct S { func method(_ x: Int) -> Int { x } }
""",
            "second.swift": r"""func one() -> Int { 1 }
""",
        }, r"""import swift shapes
import swift second
print shapes.area(2), shapes.greet("bo", 2), shapes.even(4), second.one()
double[] xs = [1, 2.5]
shapes.scale(xs, xs.length, 2)
print xs
try
    shapes.area(-1)
catch NativeError e
    print e.message
end
try
    shapes.check(10)
catch NativeError e
    print e.message
end
""", '12 hi bo hi bo  true 1\n[2, 5]\nnegative(-1.0)\nnegative(10.0)\n'),
        "fortran": (['gfortran'], {
            "solver.f90": r"""! flywheel: link m
module solver
  use iso_c_binding, only: c_int, c_double, c_char, c_bool, c_null_char, wp => c_double, c_int32_t
  implicit none
  integer, parameter :: ik = c_int
  interface
    function cabs2(x) bind(C, name="fabs") result(y)
      import :: c_double
      real(c_double), value :: x
      real(c_double) :: y
    end function
  end interface
contains
  pure real(c_double) function Hypo(a, b) bind(C)
    real(c_double), value :: a, b
    hypo = sqrt(a*a + b*b)
  end function
  function total(n, x) bind(C, name="solver_total") result(t)
    integer(ik), intent(in) :: n
    real(wp), intent(in) :: x(n)
    real(wp) :: t
    t = sum(x)
  end function
  subroutine matmul2(n, a, b, &
                     c) bind(C)
    integer(ik), value :: n
    real(wp), intent(in) :: a(n, n), b(n, n)   ! column-major
    real(wp), intent(out) :: c(n, n)
    c = matmul(a, b)
  end subroutine
  function vowels(s, n) bind(C) result(k)
    integer(c_int), value :: n
    character(kind=c_char), intent(in) :: s(*)
    integer(c_int) :: k, i
    k = 0
    do i = 1, n
      if (index("aeiou", s(i)) > 0) k = k + 1
    end do
  end function
  logical(c_bool) function even(n) bind(C)
    integer(c_int), value :: n
    even = mod(n, 2) == 0
  end function
  subroutine bump(n) bind(C)
    integer(c_int32_t), intent(inout) :: n
    n = n + 1
  end subroutine
  function assumed(x) bind(C) result(r)
    real(c_double), intent(in) :: x(:)
    real(c_double) :: r
    r = size(x)
  end function
  function unbound(x) result(r)
    real(c_double), intent(in) :: x
    real(c_double) :: r
    r = x
  end function
end module
""",
        }, r"""import fortran solver
print solver.Hypo(3, 4), solver.even(3), solver.vowels("flywheel area", 13)
double[] a = [1, 2, 3, 4]
double[] c = [0, 0, 0, 0]
print solver.total(4, a)
solver.matmul2(2, a, a, c)
print c
i32[] n = [41]
solver.bump(n)
print n
""", '5 false 5\n10\n[7, 10, 15, 22]\n[42]\n'),
        "go": (['go'], {
            "words.go": r"""// Package words
package main

import (
	"errors"
	"strings"
)

type T struct{ x int }

const raw = `{ " func Fake(x int) int {`

func (t T) Method(x int) int { return x }
func Add(a, b int) int       { return a + b }
func Join(a, b string, n int32) (string, error) {
	if n < 0 {
		return "", errors.New("negative count")
	}
	return strings.Repeat(a+b, int(n)), nil
}
func Check(ok bool) error { if !ok { return errors.New("not ok") }; return nil }
func Half(x float32) (half float64) { return float64(x) / 2 }
func At(i int) int { xs := []int{1, 2}; return xs[i] }
func Par(n int) int {
	c := make(chan int)
	for i := range n { go func() { c <- i }() }
	t := 0
	for range n { t += <-c }
	return t
}
func hidden(x int) int { return x }
func Generic[V any](x V) int { return 1 }
func main() {}
""",
            "more.go": r"""package more

import "fmt"

func Show(x int) string { return fmt.Sprintf("<%d>", x) }
""",
        }, r"""import go words
import go "more.go" as more
print words.Add(2, 3), words.Join("a", "b", 2), words.Half(3), more.Show(7), words.Par(100)
try
    words.Join("a", "b", -1)
catch NativeError e
    print e.message
end
try
    words.Check(false)
catch NativeError e
    print e.message
end
try
    words.At(5)
catch NativeError e
    print e.message
end
words.Check(true)
""", '5 abab 1.5 <7> 4950\nnegative count\nnot ok\nruntime error: index out of range [5] with length 2\n'),
        "objc": (['gnustep-config'], {
            "cocoa.m": r"""#import <Foundation/Foundation.h>
@protocol Later;
@interface Counter : NSObject { NSInteger count; }
- (NSInteger)bump;
@end
@implementation Counter
- (NSInteger)bump { count += 1; return count; }
int inside(int x) { return x; }
@end
NSString *shout(NSString *_Nonnull text) { return [text uppercaseString]; }
BOOL has(NSString *text, NSString *part) { return [text rangeOfString:part].location != NSNotFound; }
NSInteger pick(NSInteger i) { NSArray *a = [NSArray arrayWithObjects:@"a", nil]; return [[a objectAtIndex:i] length]; }
void refuse(void) { [NSException raise:@"Refused" format:@"no %d", 7]; }
Counter *counter_new(void) { return [[Counter alloc] init]; }
NSInteger counter_bump(Counter *c) { return [c bump]; }
void counter_free(id c) { [c release]; }
CGFloat half(CGFloat x) { return x / 2; }
""",
        }, r"""import objc cocoa
print cocoa.shout("héllo"), cocoa.has("flywheel", "wheel"), cocoa.pick(0), cocoa.half(3)
int c = cocoa.counter_new()
cocoa.counter_bump(c)
print cocoa.counter_bump(c)
cocoa.counter_free(c)
try
    cocoa.refuse()
catch NativeError e
    print e.message
end
""", 'HÉLLO true 1 1.5\n2\nno 7\n'),
    }

    def native_language(self, language):
        tools, files, program, expected = self.NATIVE_LANGUAGES[language]
        for name, text in files.items():
            (self.root / name).write_text(text, encoding="utf-8")
        self.source.write_text(program, encoding="utf-8")
        self.assertEqual(self.command("--check", self.source).returncode, 0)  # needs no tools
        if os.name == "nt" or (sys.platform != "darwin" and not all(shutil.which(t) for t in tools)):
            self.skipTest(f"{', '.join(tools)} not available")
        env = {**os.environ, "XDG_CACHE_HOME": str(self.root / "cache")}
        run = lambda *args: subprocess.run([str(a) for a in args], cwd=self.root, capture_output=True, text=True,
                                           encoding="utf-8", timeout=180, env=env)
        result = run(COMPILER, "--run", self.source)
        self.assertEqual((result.returncode, result.stdout), (0, expected), result.stderr)
        exe = self.root / "native-language"
        result = run(COMPILER, "--build", self.source, "-o", exe)
        self.assertEqual(result.returncode, 0, result.stderr)
        result = run(exe)
        self.assertEqual((result.returncode, result.stdout), (0, expected), result.stderr)

    def test_import_swift(self):
        self.native_language("swift")

    def test_import_fortran(self):
        self.native_language("fortran")

    def test_import_go(self):
        self.native_language("go")

    def test_import_objc(self):
        self.native_language("objc")

    def test_import_language_errors(self):
        def check(files, program, message, *flags):
            for name, text in files.items():
                (self.root / name).write_text(text, encoding="utf-8")
            self.source.write_text(program, encoding="utf-8")
            result = self.command(*(flags or ["--check"]), self.source)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(message, result.stderr)

        # What a language keeps to itself is not exposed.
        check({"a.go": "package a\nfunc Add(a, b int) int { return a + b }\nfunc hidden() int { return 1 }\n"},
              "import go a\nprint a.hidden()\n", "has no exported name 'hidden'")
        check({"b.go": "package b\nfunc hidden() int { return 1 }\n"}, "import go b\n", "begin with a capital letter")
        check({"c.f90": "function f(x) result(r)\n  real :: x, r\n  r = x\nend function\n"}, "import fortran c\n", "bind(C)")
        check({"d.f90": "program d\nend program\n"}, "import fortran d\n", "main program")
        check({"e.swift": "private func f() -> Int { 1 }\n"}, "import swift e\n", "no importable functions")
        check({"f.m": "@interface A\nint inside(void) { return 1; }\n@end\n"}, "import objc f\n", "no importable functions")
        check({"g.js": "export function f(x) { return x; }\n"}, "import js g\n", "@param {number} x")
        check({}, "import js nowhere\n", "JavaScript source for 'nowhere' not found")
        good = {"h.js": "/** @returns {number} */\nexport function f() { return 1; }\n"}
        check(good, "import js h\nprint h.f()\n", "import js needs --web", "--run")
        check({}, "import go a\n", "import go does not work with --jar", "--jar", "--native")
        check({"i.js": 'import "./i2.js";\n/** @returns {number} */\nexport function f() { return 1; }\n',
               "i2.js": 'import "./i.js";\n'}, "import js i\n", "in a circle")
        check({"j.js": 'import "./gone.js";\n/** @returns {number} */\nexport function f() { return 1; }\n'},
              "import js j\n", "'./gone.js' not found")
        # The languages' names are still names.
        self.source.write_text("var go = 1\nvar swift = 2\nvar js = go + swift\nprint js\n", encoding="utf-8")
        result = self.command("--run", self.source)
        self.assertEqual((result.returncode, result.stdout), (0, "3\n"), result.stderr)

    def test_web_import_js(self):
        if shutil.which("node") is None:
            self.skipTest("node is not installed")
        files = {
            "browser.js": r"""import { len } from "./lib/vec.js";
const re = /[/"`]{1,2}/g, tpl = `a ${ `b ${1 + 1} }` } {`;
/** Adds. @param {number} a @param {number} b
 * @returns {number} */
export function add(a, b) { return a + b; }
/** @param {string} s
 *  @param {int} [n=2] how often
 *  @returns {string} */
export const rep = (s, n = 2) => s.repeat(n);
/** @param {number} x @param {number} y @returns {number} */
function dist(x, y) { return len(x, y); }
/** @param {string} t @param {number} ms @returns {Promise<string>} */
export async function later(t, ms) { await new Promise(r => setTimeout(r, ms)); return t.toUpperCase(); }
/** @param {bigint} n @returns {Promise<bigint>} */
export function big(n) { return new Promise(r => setTimeout(() => r(n * 2n), 1)); }
/** @param {boolean} ok @returns {Promise<void>} */
export async function maybe(ok) { await null; if (!ok) throw new Error("refused"); }
/** @returns {string} */
export function wrong() { return 5; }
/** @returns {number} */
export function sneaky() { return Promise.resolve(1); }
/** @returns {int} */
export function frac() { return 1.5; }
/** @param {boolean} b @returns {boolean} */
export function flip(b) { return !b; }
export function untyped(x) { return x; }
export { dist as distance };
""",
            "typed.mjs": r"""let n = 0;
export function tick() { return ++n; }
export const wait = async (ms) => { await new Promise(r => setTimeout(r, ms)); return ms > 0; };
export function any(x) { return x; }
""",
            "typed.d.mts": r"""/** Counts. */
export declare function tick(): number;
export const wait: (ms: number) => Promise<boolean>;
export function any(x: unknown): any;
""",
            "broken.js": r"""throw new Error("no DOM");
/** @returns {number} */
export function f() { return 1; }
""",
            "lib/vec.js": r"""import { k } from './k.js';
export const len = (x, y) => Math.hypot(x, y) * k;
""",
            "lib/k.js": r"""export const k = 1;
""",
        }
        (self.root / "lib").mkdir()
        for name, text in files.items():
            (self.root / name).write_text(text, encoding="utf-8")
        self.source.write_text(r"""import js browser
import js typed
import js broken
print browser.add(1, 2.5), browser.rep("ab", 3), browser.distance(3, 4), browser.flip(true)
print browser.later("héllo", 20), browser.big(4611686018427387903), typed.tick(), typed.tick(), typed.wait(5)
browser.maybe(true)
function attempt(string name, function<void> f)
    try
        f()
    catch NativeError e
        print name, e.message
    end
end
attempt("maybe", function()
    browser.maybe(false)
end)
attempt("wrong", function()
    browser.wrong()
end)
attempt("sneaky", function()
    browser.sneaky()
end)
attempt("frac", function()
    browser.frac()
end)
attempt("broken", function()
    broken.f()
end)
var total = 0.0
for i in 0..<50 do
    total += double(browser.later("x", 1).length)
end
print total
""", encoding="utf-8")
        result = self.command("--web", self.source, "-o", self.root / "out" / "case.js")
        if result.returncode and ("Emscripten" in result.stderr or "web runtime" in result.stderr):
            self.skipTest("Flywheel was built without the web runtime, or Emscripten is missing")
        self.assertEqual(result.returncode, 0, result.stderr)
        run = subprocess.run(["node", str(self.root / "out" / "case.js")], capture_output=True, text=True,
                             encoding="utf-8", timeout=60)
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertEqual(run.stdout, '3.5 ababab 5 false\nHÉLLO 9223372036854775806 1 2 true\nmaybe refused\nwrong wrong returned number, not string\nsneaky sneaky returned a promise; declare its result as Promise<number>\nfrac frac returned 1.5, not integer\nbroken cannot load broken.js: no DOM\n50\n')
        # The program's own script must not replace the module.
        result = self.command("--web", self.source, "-o", self.root / "browser.html")
        self.assertIn("would overwrite", result.stderr)

    def test_beta8_native_imports(self):
        (self.root / "cmath.c").write_text(
            '#include <stdio.h>\nint add(int a, int b) { return a + b; }\nstatic double half(double x) { return x / 2; }\n'
            'const char *greet(const char *n) { static char b[64]; snprintf(b, sizeof b, "hi %s", n); return b; }\n'
            '_Bool even(long n) { return n % 2 == 0; }\nstruct p { int x; union { int a; float b; } u; };\nint skipped(struct p q) { return q.x; }\nint main(void) { return 0; }\n',
            encoding="utf-8",
        )
        (self.root / "text.cpp").write_text(
            '#include <string>\n#include <stdexcept>\nstd::string reverse(const std::string &s) { return std::string(s.rbegin(), s.rend()); }\n'
            'int risky(int x) { if (x < 0) throw std::invalid_argument("negative input"); return x; }\n'
            'template <typename T> T ident(T x) { return x; }\nextern "C" { int sum3(int a, int b, int c) { return a + b + c; } }\n',
            encoding="utf-8",
        )
        source = (
            'import c cmath\nimport++ text\nimport cxx "text.cpp" as same\n'
            'print cmath.add(2, 3), cmath.half(5.0), cmath.greet("fw"), cmath.even(4)\n'
            'print text.reverse("flywheel"), same.sum3(1, 2, 3)\n'
            'try\n    text.risky(-1)\ncatch NativeError e\n    print "C++:", e.message\nend\n'
        )
        expected = "5 2.5 hi fw true\nleehwylf 6\nC++: negative input\n"
        rust = shutil.which("rustc")
        if rust:
            (self.root / "fast.rs").write_text(
                'pub fn fib(n: u64) -> u64 { if n < 2 { n } else { fib(n - 1) + fib(n - 2) } }\n'
                'pub fn upper(s: &str) -> String { s.to_uppercase() }\n'
                'pub fn boom(x: i64) -> i64 { if x == 0 { panic!("zero") } 10 / x }\n',
                encoding="utf-8",
            )
            source += 'import rust fast\nprint fast.fib(20), fast.upper("rust")\ntry\n    fast.boom(0)\ncatch e\n    print e.name, e.message\nend\n'
            expected += "6765 RUST\nNativeError zero\n"
        self.source.write_text(source, encoding="utf-8")
        cache = self.root / "cache"
        env = {**os.environ, "XDG_CACHE_HOME": str(cache)}
        run = lambda *args: subprocess.run([COMPILER, *map(str, args)], cwd=self.root, capture_output=True, text=True, timeout=180, env=env)
        result = run("--run", self.source)
        self.assertEqual((result.returncode, result.stdout, result.stderr), (0, expected, ""))
        self.assertEqual(run("--check", self.source).returncode, 0)
        exe = self.root / ("native.exe" if os.name == "nt" else "native")
        result = run("--build", self.source, "-o", exe)
        self.assertEqual(result.returncode, 0, result.stderr)
        result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
        self.assertEqual((result.returncode, result.stdout), (0, expected), result.stderr)
        self.source.write_text("import c cmath\nprint cmath.skipped(1)\n", encoding="utf-8")
        self.assertIn("has no exported name 'skipped'", run("--check", self.source).stderr)
        # Pointers cross as int handles, and `// flywheel:` comments add libraries and flags.
        (self.root / "buffer.c").write_text(
            "// flywheel: link m\n// flywheel: cflags -DSCALE=3\n// flywheel(windows): link user32\n"
            "#include <math.h>\n#include <stdlib.h>\n"
            "typedef struct { double *data; long count; } Buffer;\n"
            "Buffer *buffer_new(long count) { Buffer *b = malloc(sizeof *b); b->data = calloc(count, sizeof(double)); b->count = count; return b; }\n"
            "void buffer_set(Buffer *b, long i, double v) { b->data[i] = v * SCALE; }\n"
            "double buffer_norm(const Buffer *b) { double s = 0; for (long i = 0; i < b->count; i++) s += b->data[i] * b->data[i]; return sqrt(s); }\n"
            "const double *buffer_data(const Buffer *b) { return b->data; }\n"
            "double peek(const double *values, long i) { return values[i]; }\n"
            "void *nothing(void) { return 0; }\n"
            "void buffer_free(Buffer *b) { free(b->data); free(b); }\n",
            encoding="utf-8",
        )
        self.source.write_text(
            "import c buffer\nint b = buffer.buffer_new(2)\nbuffer.buffer_set(b, 0, 1.0)\n"
            "buffer.buffer_set(b, 1, 4.0 / 3.0)\nprint buffer.buffer_norm(b), buffer.peek(buffer.buffer_data(b), 0), buffer.nothing() == 0\n"
            "buffer.buffer_free(b)\n",
            encoding="utf-8",
        )
        result = run("--run", self.source)
        self.assertEqual((result.returncode, result.stdout, result.stderr), (0, "5 3 true\n", ""))
        result = run("--build", self.source, "-o", exe)
        self.assertEqual(result.returncode, 0, result.stderr)
        result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
        self.assertEqual((result.returncode, result.stdout), (0, "5 3 true\n"), result.stderr)
        (self.root / "wrong.c").write_text("// flywheel: frobnicate x\nint one(void) { return 1; }\n", encoding="utf-8")
        self.source.write_text("import c wrong\nprint wrong.one()\n", encoding="utf-8")
        self.assertIn("unknown directive `flywheel: frobnicate`", run("--check", self.source).stderr)
        (self.root / "wrong.c").write_text("// flywheel: pkg no-such-package-for-flywheel\nint one(void) { return 1; }\n", encoding="utf-8")
        result = run("--run", self.source)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("no-such-package-for-flywheel", result.stderr)

    def test_top_level_return(self):
        source = 'print "start"\nint code = 3\ntry\n    for i in [1, 2] do\n        if i == 2 do\n            return code + i\n        end\n    end\nfinally\n    print "finally"\nend\nprint "unreachable"\n'
        self.source.write_text(source, encoding="utf-8")
        result = self.command("--run", self.source)
        self.assertEqual((result.returncode, result.stdout), (5, "start\nfinally\n"), result.stderr)
        exe = self.root / ("exit.exe" if os.name == "nt" else "exit")
        result = self.command("--build", self.source, "-O3", "-o", exe)
        self.assertEqual(result.returncode, 0, result.stderr)
        result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=15)
        self.assertEqual((result.returncode, result.stdout), (5, "start\nfinally\n"))
        self.source.write_text('print "x"\nreturn\n', encoding="utf-8")
        result = self.command("--run", self.source)
        self.assertEqual((result.returncode, result.stdout), (0, "x\n"), result.stderr)
        markup = "import html.*\nreturn <p>hi</p>\n"
        for command, source, message in [
            ("--run", 'return "hi"\n', "top-level return expects an int exit status"),
            ("--run", markup, "needs `flywheel --desktop` or `flywheel --serve`"),
            ("--serve", 'print "x"\n', "expects the program to `return` an element"),
            ("--desktop", 'return true\n', "int exit status, element, or fragment"),
        ]:
            with self.subTest(command=command, source=source):
                self.source.write_text(source, encoding="utf-8")
                result = self.command(command, self.source)
                self.assertEqual(result.returncode, 1)
                self.assertIn(message, result.stderr)
        self.source.write_text(markup, encoding="utf-8")
        self.assertEqual(self.command("--check", self.source).returncode, 0)
        # desktop and serve may still exit early with a status instead of showing a page.
        self.source.write_text('import html.*\nif true do\n    return 4\nend\nreturn <p>x</p>\n', encoding="utf-8")
        self.assertEqual(self.command("--desktop", self.source).returncode, 4)
        self.source.write_text('import html.*\nif false do\n    return <p>x</p>\nend\n', encoding="utf-8")
        result = self.command("--serve", self.source)
        self.assertEqual(result.returncode, 1)
        self.assertIn("ended without returning an element or fragment", result.stderr)
        (self.root / "helper.fw").write_text("return 1\n", encoding="utf-8")
        self.source.write_text("import helper\n", encoding="utf-8")
        result = self.command("--run", self.source)
        self.assertIn("at the top level of the main file", result.stderr)
        self.source.write_text(markup, encoding="utf-8")
        result = subprocess.run(
            [COMPILER, "--desktop", str(self.source)],
            cwd=self.root, capture_output=True, text=True, timeout=45,
            env={**os.environ, "FLYWHEEL_DESKTOP_BACKEND": str(self.root / "missing-backend")},
        )
        self.assertEqual(result.returncode, 1)
        self.assertIn("DesktopError", result.stderr)

    def test_serve_command(self):
        import queue
        import threading
        import urllib.request

        self.source.write_text(
            'import html.*\nstring name = "Ann"\nreturn <html><body><h1>Hi {name}</h1></body></html>\n',
            encoding="utf-8",
        )
        process = subprocess.Popen(
            [COMPILER, "--serve", str(self.source), "--port", "0"],
            cwd=self.root, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )

        def stop():
            if process.poll() is None:
                process.terminate()
            process.communicate(timeout=10)

        self.addCleanup(stop)
        lines = queue.Queue()
        threading.Thread(target=lambda: lines.put(process.stdout.readline()), daemon=True).start()
        line = lines.get(timeout=30)
        self.assertTrue(line.startswith("Serving at http://127.0.0.1:"), line)
        url = line.split()[-1]
        with urllib.request.urlopen(url, timeout=5) as response:
            self.assertEqual(response.headers["Content-Type"], "text/html; charset=utf-8")
            self.assertEqual(response.read(), b"<html><body><h1>Hi Ann</h1></body></html>")
        with self.assertRaises(urllib.error.HTTPError) as missing:
            urllib.request.urlopen(url + "other", timeout=5)
        self.assertEqual(missing.exception.code, 404)
        missing.exception.close()


# Void tags and components without `attr inner` may leave out their closing tag.
POSITIVE.update({
    "markup_implicit_void_close": (
        'elements kv\n    kv-list: *\n    kv-item void: key\nend\n'
        'component Item = <kv-item key={attr key} />\n'
        'component Box = <kv-list>{attr inner}</kv-list>\n'
        'print <kv-list><kv-item key="a"><kv-item key="b"></kv-list>\n'
        'print <Box>x<Item key="1"><Item key="2">y</Box>\n',
        '<kv-list><kv-item key="a"></kv-item><kv-item key="b"></kv-item></kv-list>\n'
        '<kv-list>x<kv-item key="1"></kv-item><kv-item key="2"></kv-item>y</kv-list>\n'),
    "markup_component_nested_in_itself": (
        'import html.*\ncomponent Box = <div class="box">{attr inner}</div>\n'
        'print <Box><Box><Box>x</Box></Box></Box>\n',
        '<div class="box"><div class="box"><div class="box">x</div></div></div>\n'),
    "cogwheel_library": (
        'import cogwheel\n'
        'var doc = cogwheel.parse("Intro\\n\\n# Main\\n\\n## User\\n\\n> name = danny\\n> port = 80\\n\\n```\\n> no = entry\\n```\\n")\n'
        'print doc["#Main"]["#User"][">name"], doc.getById("User").get_int("port") + 1, doc.selectorAll()[">port"]\n'
        'print doc.has(">no"), doc.selectorAll().has(">no"), doc.to_map()\n'
        'doc.getById("User").set("name", "  x ")\n'
        'print doc.getById("User").entries()[0].source().trim()\n'
        'var m = cogwheel.from_markup(<cogwheel.cw><cogwheel.heading name="A"><cogwheel.rawstr>Hi</cogwheel.rawstr><cogwheel.conf key="k" value="v"></cogwheel.heading></cogwheel.cw>)\n'
        'print m["#A"].get("k"), m["#A"].text()\n',
        'danny 81 80\nfalse false {"Main.User.name": "danny", "Main.User.port": "80"}\n> name = "  x "\nv Hi\n'),
})
if os.name != "nt":
    POSITIVE.update({
        "os_background_processes": (
            'import os\n'
            'var done = os.start(["sh", "-c", "exit 4"])\n'
            'print os.wait(done), os.alive(done), os.wait(done)\n'
            'var p = os.process(["sh", "-c", "sleep 5"])\n'
            'var slow = p.start()\n'
            'print os.alive(slow), os.kill(slow), os.wait(slow), os.pid() > 0\n'
            'try\n    os.start(["/no/such/program"])\ncatch ProcessError e\n    print e.message\nend\n',
            '4 false 4\ntrue true -15 true\n'
            "cannot start process '/no/such/program': No such file or directory\n"),
    })
NEGATIVE.update({
    "markup_implicit_close_not_void": (
        'import html.*\nprint <div><p>text</div>\n',
        "<p> needs a closing tag </p>"),
})


# `unless c` is `if not (c)`; a match expression produces the value of its chosen case.
POSITIVE.update({
    "unless_statement": (
        'bool ok = false\nint x = 3\n'
        'unless ok do\n    print "not ok"\nelse do\n    print "ok"\nend\n'
        'unless x > 5 run print("small")\n'
        'unless x == 3 do\n    print "no"\nelse unless x == 4 do\n    print "three"\nend\n'
        'unless ok or x == 3 run print("skipped")\nelse run print("else run")\n'
        'unless x == 3 do\n    print "a"\nelse if x == 3 do\n    print "b"\nend\n',
        'not ok\nsmall\nthree\nelse run\nb\n'),
    "match_expression": (
        'enum Shape\n    Circle(double radius)\n    Rect(double width, double height)\n    Empty\nend\n'
        'class Animal\n    string name\nend\nclass Dog extends Animal\nend\nclass Cat extends Animal\nend\n'
        'function area(Shape s) returns double\n'
        '    return match s\n        case Shape.Circle(r) => 3.0 * r * r\n'
        '        case Shape.Rect(w, h) => w * h\n        case Shape.Empty => 0.0\n    end\nend\n'
        'print area(Shape.Rect(2.0, 3.0)), area(Shape.Circle(1.0)), area(Shape.Empty)\n'
        'int x = 3\n'
        'string s = match x\n    case 1 => "one"\n    case 2, 3 => "two or three"\n    else => "other"\nend\n'
        'print s\n'
        'for n in [0, 5, 15, 42] do\n'
        '    print match n case 0 => "zero" case 1..9 => "small" case int k if k < 20 => "teen {k}" else => "big" end\n'
        'end\n'
        "var grade = match 87\n    case 90..100 => 'A'\n    case 80..<90 => 'B'\n    else => 'C'\nend\n"
        'double mixed = match x case 3 => 1 else => 2.5 end\n'
        'string? none = match x\n    case 3 => null\n    else => "x"\nend\n'
        'print grade, mixed, none otherwise "none"\n'
        'Animal a = Cat("Tom")\n'
        'print match a\n    case Dog d => "dog {d.name}"\n    case Cat c => "cat {c.name}"\n    else => "?"\nend\n'
        'print (match x case 3 => 10 else => 20 end) + 1, [match true case true => "t" case false => "f" end]\n'
        'var i = 0\nwhile (match i case 3 => false else => true end) do\n    i += 1\nend\n'
        'var f = function(int n) => match n case 0 => "z" else => "nz" end\n'
        'Result<int, string> res = Result.error("bad")\n'
        'print i, f(0), f(2), match res case ok v => "ok {v}" case error e => "error {e}" end\n'
        'class Counter\n    private int count = 0\n    function bump()\n        this.count += 1\n    end\n'
        '    function label() returns string\n        return match this.count\n'
        '            case 0 => "none"\n            case 1 => "one"\n            else => "many"\n        end\n    end\nend\n'
        'var c = Counter()\nprint c.label()\nc.bump()\nprint c.label()\n',
        '6 3 0\ntwo or three\nzero\nsmall\nteen 15\nbig\nB 1 none\ncat Tom\n11 ["t"]\n3 z nz error bad\nnone\none\n'),
})
NEGATIVE.update({
    "match_expression_exhaustive": ('print match 3\n    case 1 => "a"\nend\n', "match is not exhaustive"),
    "match_expression_do": ('print match 3\n    case 1 do\n        print "a"\nend\n',
                            "a match expression's cases are 'case pattern => value'"),
    "match_expression_else_do": ('print match 3 case 1 => "a" else do "b" end\n',
                                 "a match expression ends with 'else => value'"),
    "match_expression_types": ('var q = match 3 case 1 => "a" else => 2 end\n',
                               "the cases of a match expression have different types"),
    "unless_bool": ('unless 1 do\n    print 1\nend\n', "'not' requires bool"),
    "unless_identifier": ('var unless = 1\n', "expected identifier"),
})


# `a otherwise b` (formerly `a ?? b`); quantities in math.min/max/clamp/abs, `%`, `comparable`
# constraints, and struct fields.
POSITIVE.update({
    "otherwise_fallback": (
        'int? a = null\nint? b = 3\nstring? s = null\n'
        'print a otherwise 10, b otherwise 10, (s otherwise "xy").length, a otherwise b otherwise 7\n'
        'var n = a otherwise\n    5\nprint n\n'
        'function first(int[] xs) returns int?\n    return xs[0] if xs.length > 0 else null\nend\n'
        'var calls = 0\nfunction fallback() returns int\n    calls += 1\n    return -1\nend\n'
        'print first([4]) otherwise fallback(), first([]) otherwise fallback(), calls\n',
        '10 3 2 3\n5\n4 -1 1\n'),
    "quantity_math": (
        'import time\nimport metric\nimport math\nunitns angle\nunit angle.deg = 1\n'
        'print math.min(3s, 500ms, 2s), math.max(1m, 30cm), math.clamp(80deg, 5deg, 70deg)\n'
        'print math.min(2s, 1.5s), math.abs(-3m), math.abs(-2.5s), math.abs(4cm)\n'
        'print 400deg % 360deg, 7s % 2s, 90s % 1min, 1.5min % 40s, -30deg % 360deg\n'
        'function least<T is comparable>(T a, T b) returns T\n    return a if a < b else b\nend\n'
        'print least(3s, 2s), least(4, 1)\n',
        '500ms 1m 70deg\n1.5s 3m 2.5s 4cm\n40deg 1s 30s 10s -30deg\n2s 1\n'),
    "quantity_struct_fields": (
        'import time\nimport metric\n'
        'struct Spark\n    double x\n    float[time] life = 800ms\n    int[metric.length] height = 2m\nend\n'
        'var s = Spark(1.0)\ns.life -= 300ms\ns.height += 50cm\nprint s\n'
        'Spark[] sparks = [Spark(1.0), Spark(2.0, 1s)]\nsparks.push(Spark(3.0, 0.25s, 1km))\n'
        'sparks[0].life = 2min\n'
        'print sparks, sparks[0] == Spark(1.0, 120s), sparks[1] == Spark(2.0, 1000ms, 200cm)\n'
        'Spark copy = sparks[2]\ncopy.life = 0s\nprint sparks[2].life, copy.life\n'
        'float[time] total = 0s\nfor sp in sparks do\n    total += sp.life\nend\nprint total\n',
        'Spark(x=1, life=500ms, height=250cm)\n'
        '[Spark(x=1, life=2min, height=2m), Spark(x=2, life=1s, height=2m), Spark(x=3, life=0.25s, height=1km)] true true\n'
        '0.25s 0s\n121.25s\n'),
})
NEGATIVE.update({
    "nullish_operator_renamed": ('int? a = null\nprint a ?? 1\n', "'??' was renamed to 'otherwise'"),
    "otherwise_reserved": ('var otherwise = 1\n', "expected identifier"),
    "quantity_math_mixed": ('import time\nimport math\nprint math.min(3s, 2)\n',
                            "math.min cannot mix int[time] and int"),
    "quantity_math_namespaces": ('import time\nimport metric\nimport math\nprint math.max(3s, 2m)\n',
                                 "math.max needs quantities of one namespace"),
    "quantity_mod_number": ('import time\nprint 5s % 2\n', "cannot use % on int[time] and int"),
    "struct_nullable_quantity": ('import time\nstruct S\n    float[time]? t = null\nend\nprint S()\n',
                                 "struct fields are numbers, quantities"),
})

POSITIVE.update({
    "deep_copy_graph": (
        'struct P\n    double x = 0\nend\n'
        'class Node\n    string name\n    Node? next = null\n    weak<Node>? back = null\n    int[] hits = []\nend\n'
        'class Handle\n    int id\n    destructor()\n        print("free", this.id)\n    end\nend\n'
        'class State\n    Node[] nodes = []\n    Node? first = null\n    P[] path = []\n    map<string, int> meter = {}\n'
        '    Handle texture = Handle(5)\nend\n'
        'var s = State()\nvar a = Node("a")\nvar b = Node("b")\na.next = b\nb.next = a\nb.back = weak(a)\n'
        's.nodes.push(a)\ns.nodes.push(b)\ns.first = a\ns.path.push(P(1))\ns.meter["super"] = 50\n'
        'var c = deep_copy(s)\na.hits.push(1)\ns.path[0].x = 9\ns.meter["super"] = 0\n'
        'var ca = c.nodes[0]\nvar cb = ca.next otherwise ca\nvar back = cb.back otherwise weak(a)\n'
        'print c.first == ca, ca == a, cb.next == ca, back.get() == ca, ca.hits.length\n'
        'print c.path[0].x, c.meter["super"], c.texture == s.texture\n'
        'print deep_copy(3), deep_copy(P(2)).x, deep_copy("hi"), deep_copy([[1], [2]])\n'
        'int[]? none = null\nprint deep_copy(none)\n',
        'true false true true 0\n1 50 true\n3 2 hi [[1], [2]]\nnull\nfree 5\n'),
    "random_generator": (
        'import random\nvar a = random.generator(42)\nvar b = random.generator(42)\n'
        'int[] xs = []\nint[] ys = []\nfor i in 0..<5 do\n    xs.push(a.integer(1, 100))\n    ys.push(b.integer(1, 100))\nend\n'
        'print xs.join(",") == ys.join(","), a.step()\n'
        'var c = a.copy()\nprint a.random() == c.random(), random.generator(7).step(), random.generator(-7).step() > 0\n'
        'var counts = [0, 0, 0]\nvar g = random.generator(1)\nfor i in 0..<3000 do\n    counts[g.below(3)] += 1\nend\n'
        'print counts.all(function(int n) => n > 900), g.shuffled([1, 2, 3]).length, g.sample([1, 2, 3], 2).length\n'
        'var saved = deep_copy(g)\nprint g.integer(0, 1000000) == saved.integer(0, 1000000)\n',
        'true 1382922524\ntrue 952341680 true\ntrue 3 2\ntrue\n'),
    "udp_sockets": (
        'import net\nvar server = net.udp("127.0.0.1", 0)\nvar client = net.udp()\n'
        'print server.receive() == null\nclient.connect("127.0.0.1", server.port())\n'
        'print client.send("ping")\nprint server.wait(2.0)\nprint server.receive()\n'
        'print server.reply("pong")\nprint client.wait(2.0), client.receive()\n'
        'print client.send_to("again", "127.0.0.1", server.port())\nserver.wait(2.0)\nprint server.receive()\nserver.close()\n',
        'true\ntrue\ntrue\nping\ntrue\ntrue pong\ntrue\nagain\n'),
    "hot_without_reload": ('import hot\nprint hot.enabled(), hot.reload()\n', 'false false\n'),
    # Built-in names: the values depend on the implementation and machine, so this checks shapes.
    "builtin_names": (
        'print __file__.length > __dir__.length, __file__.starts_with(__dir__), __dir__ != ""\n'
        'print __line__\nprint __args__.length\n'
        'print __impl__ in ["flywheel", "lite", "js"], __os__ != "", __arch__ != ""\n'
        'print __version__.split(".").length >= 2, __flywheel__.split(".").length >= 2\n'
        'function where() returns int\n    return __line__\nend\nprint where()\n'
        'function shadowed() returns string\n    string __os__ = "mine"\n    return __os__\nend\n'
        'print shadowed()\nvar f = function() => __line__\nprint f()\n',
        'true true true\n2\n0\ntrue true true\ntrue true\n7\nmine\n15\n'),
})
NEGATIVE.update({
    "otherwise_needs_nullable": ('var x = 1\nprint x otherwise 2\n', "'otherwise' requires a nullable left operand, not int"),
    "udp_methods": ('import net\nvar u = net.udp()\nu.accept()\n', "net.udp_socket has send_to"),
    "hot_functions": ('import hot\nhot.start()\n', "hot has reload and enabled"),
})

# 2.29: built-in vector2/3/4 and slice types (stdlib/fw/_prelude.fw), a:b slices and operator :,
# named arguments, x .= member, x++ / x--, and ** / **=.
POSITIVE.update({
    'builtin_vectors': (
        'var a = vector3(1, 2, 3)\nvar b = vector3(x=1, y=2, z=3)\nvar c = <vector3 x=1 y=2 z=3>\nprint a, a == b, b == c, a.x + a.y + a.z\nvar p = <vector2 x=0 y=0>\nprint p.up(), p.north(2), p.down(), p.south(), p.left(), p.west(), p.right(), p.east(3)\nprint p.movex(5), p.movey(-1), p.up().right().up()\nvar q = vector3()\nprint q.forward(), q.backward(2), q.movez(4), q.up().east()\nvar r = <vector4 w=1>\nprint r.ana(), r.kata(2), r.movew(3), r.forward().up()\nprint <vector2 x=0 y=0>..<vector2 x=2 y=2>\nprint vector3(0, 0, 0)..vector3(1, 1, 0)\nprint vector2(3, 0)..vector2(1, 0), vector2(5, 5)..vector2(5, 5)\nint n = 4\nvar m = <vector2 x={n} y={n * 2}>\nprint m, m + vector2(1, 1), m - vector2(1, 1), m * 2, m // 3, -m\nprint m[0], m[1], m.dot(vector2(1, 2)), m.length_squared(), vector2(3, 4).length()\nprint m.manhattan(vector2()), m.chebyshev(vector2()), vector2(-2, 3).abs(), vector2(-2, 0).sign()\nprint vector3(1, 0, 0).cross(vector3(0, 1, 0)), vector2(1, 2).extend(3), vector4(1, 2, 3, 4).xyz()\nprint vector2(1, 1).neighbors().length, vector3().neighbors().length, vector4().neighbors().length\nprint vector2(9, -9).clamp(vector2(0, 0), vector2(5, 5)), vector2(1, 0).turned_left()\nvar pos = vector2(0, 0)\npos .= up()\npos .= right(3)\npos.x += 1\nprint pos\nvector2[] path = []\nfor cell in <vector2 x=0 y=0>..<vector2 x=1 y=2> do\n    path.push(cell)\nend\nprint path.length, path[path.length - 1], vector2(1, 2) in path\n',
        '<vector3 x=1 y=2 z=3> true true 6\n<vector2 x=0 y=1> <vector2 x=0 y=2> <vector2 x=0 y=-1> <vector2 x=0 y=-1> <vector2 x=-1 y=0> <vector2 x=-1 y=0> <vector2 x=1 y=0> <vector2 x=3 y=0>\n<vector2 x=5 y=0> <vector2 x=0 y=-1> <vector2 x=1 y=2>\n<vector3 x=0 y=0 z=1> <vector3 x=0 y=0 z=-2> <vector3 x=0 y=0 z=4> <vector3 x=1 y=1 z=0>\n<vector4 x=0 y=0 z=0 w=2> <vector4 x=0 y=0 z=0 w=-1> <vector4 x=0 y=0 z=0 w=4> <vector4 x=0 y=1 z=1 w=1>\n(<vector2 x=0 y=0>, <vector2 x=0 y=1>, <vector2 x=1 y=1>, <vector2 x=1 y=2>, <vector2 x=2 y=2>)\n(<vector3 x=0 y=0 z=0>, <vector3 x=0 y=1 z=0>, <vector3 x=1 y=1 z=0>)\n(<vector2 x=3 y=0>, <vector2 x=2 y=0>, <vector2 x=1 y=0>) (<vector2 x=5 y=5>,)\n<vector2 x=4 y=8> <vector2 x=5 y=9> <vector2 x=3 y=7> <vector2 x=8 y=16> <vector2 x=1 y=2> <vector2 x=-4 y=-8>\n4 8 20 80 5\n12 8 <vector2 x=2 y=3> <vector2 x=-1 y=0>\n<vector3 x=0 y=0 z=1> <vector3 x=1 y=2 z=3> <vector3 x=1 y=2 z=3>\n4 6 8\n<vector2 x=5 y=0> <vector2 x=0 y=1>\n<vector2 x=4 y=1>\n4 <vector2 x=1 y=2> true\n'),
    'slices': (
        'var text = "hello world"\nprint text[0:5], text[6:], text[:5], text[-5:], text[:-6], text[::-1], text[::2], text[1:8:3]\nprint text[20:], text[3:1], "[" + text[5:6] + "]", "ünïcode"[1:4]\nint[] xs = [1, 2, 3, 4, 5, 6]\nprint xs[1:3], xs[:2], xs[4:], xs[:-1], xs[-2:], xs[::-1], xs[1::2], xs[::3], xs[:]\nprint xs[5:1:-1], xs[-1:-4:-1], xs[10:20]\nstring[] words = ["a", "b", "c", "d"]\nprint words[1:3], words[::-1]\nslice s = 1:4\nprint s, s.start, s.stop, s.step, s.length(), s.to_array(), xs[s], text[s]\nvar stepped = 10:0:-3\nprint stepped, stepped.length(), stepped.to_array(), 7 in stepped, 8 in stepped\nfor i in 0:3 do\n    print i\nend\nint total = 0\nfor i in 1:101 do\n    total += i\nend\nprint total, 3 in 0:10, 10 in 0:10, (0:10:2).contains(4)\nprint (2:6).positions(10), (-3:100).positions(5), (0:0).length()\nint lo = 2\nint? hi = null\nprint xs[lo:hi otherwise 4]\nclass Rows\n    string[] rows = ["r0", "r1", "r2", "r3"]\n    function operator [](slice part) returns string[]\n        string[] out = []\n        for i in part.positions(this.rows.length) do\n            out.push(this.rows[i])\n        end\n        return out\n    end\nend\nvar rows = Rows()\nprint rows[1:3], rows[::-1], rows[2:]\nclass Span\n    int from\n    int to\n    function operator :(Span other) returns Span\n        return Span(this.from, other.to)\n    end\nend\nvar joined = Span(1, 2):Span(5, 9)\nprint joined.from, joined.to\nvar m = {"a": 1, "b": 2}\nmap<int, string> names = {1: "one"}\nprint m["b"], names[1], "{text[0:5]}"\n',
        'hello world hello world hello dlrow olleh hlowrd eoo\n  [ ] nïc\n[2, 3] [1, 2] [5, 6] [1, 2, 3, 4, 5] [5, 6] [6, 5, 4, 3, 2, 1] [2, 4, 6] [1, 4] [1, 2, 3, 4, 5, 6]\n[6, 5, 4, 3] [6, 5, 4] []\n["b", "c"] ["d", "c", "b", "a"]\n1:4 1 4 1 3 [1, 2, 3] [2, 3, 4] ell\n10:0:-3 4 [10, 7, 4, 1] true false\n0\n1\n2\n5050 true false true\n[2, 3, 4, 5] [2, 3, 4] 0\n[3, 4]\n["r1", "r2"] ["r3", "r2", "r1", "r0"] ["r2", "r3"]\n1 9\n2 one hello\n'),
    'named_arguments': (
        'function greet(string name, string greeting = "Hello", string mark = "!") returns string\n    return "{greeting}, {name}{mark}"\nend\nprint greet("Ann"), greet("Ann", mark="?"), greet(mark=".", name="Bo"), greet("Cy", "Hi", mark="")\nclass Window\n    string title\n    int width = 640\n    int height = 480\n    function resize(int width = 0, int height = 0) returns string\n        return "{width}x{height}"\n    end\nend\nvar w = Window("main", height=100)\nprint w.title, w.width, w.height, w.resize(height=5), w.resize(width=3)\nclass Account\n    string owner\n    int balance\n    constructor(string owner, int balance = 10)\n        this.owner = owner\n        this.balance = balance\n    end\nend\nvar acct = Account(balance=99, owner="Dee")\nprint acct.owner, acct.balance, Account("Eve").balance\nstruct Size\n    int w = 1\n    int h = 1\nend\nprint Size(h=3), Size(2), Size()\nfunction pick<T>(T first, T second, bool swap = false) returns T\n    return second if swap else first\nend\nprint pick(1, 2, swap=true), pick(second="b", first="a")\n',
        'Hello, Ann! Hello, Ann? Hello, Bo. Hi, Cy\nmain 640 100 0x5 3x0\nDee 99 10\nSize(w=1, h=3) Size(w=2, h=1) Size(w=1, h=1)\n2 a\n'),
    'increment_member_assign_power': (
        'string name = "  danny  "\nname .= trim()\nname .= upper()\nprint name\nvar words = "a,b,c"\nwords .= split(",").join("-")\nprint words\nint n = 5\nn++\nn++\nn--\n++n\n--n\n--n\nprint n\nint[] counts = [0, 0]\ncounts[1]++\ncounts[1]++\ncounts[0]--\nprint counts\nprint 2 ** 10, -2 ** 2, 2 ** 3 ** 2, 2.0 ** -1, 9 ** 0.5, 3 ** 0\nint p = 3\np **= 3\ndouble d = 2\nd **= 3\nprint p, d\nint a = 7\nint b = 2\nprint a--b, a - -b, a-b\n',
        'DANNY\na-b-c\n5\n[-1, 2]\n1024 -4 512 0.5 3 1\n27 8\n9 9 5\n'),
})
POSITIVE.update({
    # Only an interpolation uses the prelude: its sub-parser's use still loads it.
    # Vector components are doubles; integers of any kind convert into them.
    "vector_doubles": (
        'var a = <vector3 1 2.5 3>\nvar b = <vector2 x=1.5 y=-.25>\nint n = 4\nvar d = <vector3 {n} -1 z=2e1>\nprint a, b, d, a == vector3(1, 2.5, 3)\n'
        'var c = vector2(0.5, 1)\nprint c * 1.5, c / 2, c // 0.3, c.up(0.5), a[1], b.dot(c), b.manhattan(c)\n'
        'print <vector2 0 0>..<vector2 2.5 1>\nint col = 3\nint row = 7\nvar g = vector2(col, row)\n'
        'print g * col, g.up(row), <vector2 {col} {row}>, g.extend(col)\ng.x = n\ng.y += n\nprint g, <vector4 1 2>\n',
        '<vector3 x=1 y=2.5 z=3> <vector2 x=1.5 y=-0.25> <vector3 x=4 y=-1 z=20> true\n'
        '<vector2 x=0.75 y=1.5> <vector2 x=0.25 y=0.5> <vector2 x=1 y=3> <vector2 x=0.5 y=1.5> 2.5 0.5 2.25\n'
        '(<vector2 x=0 y=0>, <vector2 x=1 y=0>, <vector2 x=2 y=0>, <vector2 x=2 y=1>, <vector2 x=2.5 y=1>)\n'
        '<vector2 x=9 y=21> <vector2 x=3 y=14> <vector2 x=3 y=7> <vector3 x=3 y=7 z=3>\n<vector2 x=4 y=11> <vector4 x=1 y=2 z=0 w=0>\n'),
    "vector_range_tuple": (
        'var a = <vector2 0 0>\nvar cells = a..<vector2 1 1>\nprint cells, cells.length, cells[2], <vector2 0 1> in cells, <vector2 1 0> in cells\n'
        'for c in a..vector2(0, 2) run print c\nprint <vector4 1 2 3 4>..<vector4 1 2 3 4>, 0..<3\n'
        'class Day\n    int n\n    constructor(int n)\n        this.n = n\n    end\n'
        '    function operator ..(Day last) returns int[]\n        int[] out = []\n        for i in this.n..last.n run out.push(i)\n        return out\n    end\nend\n'
        'print Day(2)..Day(4)\nfor d in Day(1)..Day(2) run print d\n',
        '(<vector2 x=0 y=0>, <vector2 x=0 y=1>, <vector2 x=1 y=1>) 3 <vector2 x=1 y=1> true false\n'
        '<vector2 x=0 y=0>\n<vector2 x=0 y=1>\n<vector2 x=0 y=2>\n(<vector4 x=1 y=2 z=3 w=4>,) (0, 1, 2)\n[2, 3, 4]\n1\n2\n'),
    # Geometry on the built-in vectors (vecmath's Mat4 and Quat take them).
    "vector_geometry": (
        'var a = <vector3 3 4 0>\nprint a.normalized(), a.lerp(vector3(), 0.5), a.limited(1), a.toward(vector3(), 2), a.angle_to(<vector3 0 0 1>)\n'
        'var b = <vector2 0 1>\nprint b.angle(), vector2.from_angle(0), b.cross(<vector2 1 0>), b.reflected(<vector2 0 -1>), vector2(2, 0).rotated(180).x\n'
        'print <vector4 2 4 6 2>.projected(), vector4().normalized(), <vector4 0 0 0 4>.lerp(vector4(), 0.25)\nvar p = a\np .= normalized()\nprint p, vector2().toward(<vector2 3 4>, 10)\n',
        '<vector3 x=0.6 y=0.8 z=0> <vector3 x=1.5 y=2 z=0> <vector3 x=0.6 y=0.8 z=0> <vector3 x=1.8 y=2.4 z=0> 90\n'
        '90 <vector2 x=1 y=0> -1 <vector2 x=0 y=-1> -2\n'
        '<vector3 x=1 y=2 z=3> <vector4 x=0 y=0 z=0 w=0> <vector4 x=0 y=0 z=0 w=3>\n<vector3 x=0.6 y=0.8 z=0> <vector2 x=3 y=4>\n'),
    "prelude_from_interpolation": ('var xs = [1, 2, 3]\nprint "{xs[1:]} {2 ** 3} {<vector2 x=1>}"\n',
                                   '[2, 3] 8 <vector2 x=1 y=0>\n'),
})
NEGATIVE.update({
    "named_unknown": ('function f(int a) returns int\n    return a\nend\nprint f(b=1)\n', "has no parameter 'b' (it takes a)"),
    "named_twice": ('var v = vector2(x=1, x=2)\n', "argument 'x' is given twice"),
    "named_missing": ('function f(int a, int b) returns int\n    return a + b\nend\nprint f(b=1)\n', "missing argument 'a'"),
    "named_positional_after": ('function f(int a, int b) returns int\n    return a\nend\nprint f(a=1, 2)\n', "positional arguments come before named ones"),
    "named_builtin": ('print len(x=1)\n', "named arguments (x=...) work in calls"),
    "vector_markup_word": ('var v = <vector2 x=abc>\n', "must be a number or {expression}"),
    "vector_markup_too_many": ('var v = <vector2 1 2 3>\n', "<vector2> takes at most 2 components"),
    "vector_markup_positional_twice": ('var v = <vector2 1 x=2>\n', "argument 'x' is given twice"),
    "vector_range_colon": ('print <vector2 0 0>:<vector2 1 1>\n', "the cells between two vectors are a range, a..b, not a:b"),
    "vector_range_half_open": ('var a = vector2()\nprint a ..< vector2(1, 1)\n', "struct vector2 has no '..<' range"),
    "range_operator_missing": ('struct P\n    int x = 0\nend\nprint P()..P()\n', "struct P does not define operator .."),
    "vector_markup_axis": ('var v = <vector2 z=1>\n', "vector2 has the components xy, not 'z'"),
    "slice_strings": ('print "a":"b"\n', "':' makes a slice of two integers"),
    "slice_map": ('var m = {"a": 1}\nprint m[0:1]\n', "slices pick part of a string or an array"),
    "member_assign_needs_member": ('int x = 1\nx .= 2\n', "'.=' expects a member after it"),
    "power_strings": ('print "a" ** 2\n', "operator '**' requires numbers"),
})
TRAPS.update({
    "power_overflow": ('print 10 ** 19\n', "integer overflow"),
    "power_negative": ('print 2 ** -1\n', "an integer power needs an exponent of 0 or more"),
    "slice_zero_step": ('print [1, 2][::0]\n', "a slice step cannot be 0"),
})
MODULE_CASES.extend([
    (
        "relative_imports",
        {
            "main.fw": "import .game.play\nprint play.run()",
            "game/play.fw": "import .rules\nimport ..shared.util\nfunction run() returns string\n    return rules.name() + \" \" + util.name()\nend",
            "game/rules.fw": "function name() returns string\n    return \"rules\"\nend",
            "shared/util.fw": "function name() returns string\n    return \"util\"\nend",
        },
        "rules util\n",
    ),
    (
        "project_root_and_groups",
        {
            "pulley.toml": "[package]\nname = \"demo\"\n",
            "main.fw": "import .src.app",
            "src/app.fw": "import @lib.ui\nimport @lib.ui.{button, slider as s}\nimport \"@/lib/ui/button.fw\" as b2\nprint ui.name(), button.label(), s.label(), b2.label()",
            "lib/ui/ui.fw": "function name() returns string\n    return \"ui\"\nend",
            "lib/ui/button.fw": "function label() returns string\n    return \"button\"\nend",
            "lib/ui/slider.fw": "function label() returns string\n    return \"slider\"\nend",
        },
        "ui button slider button\n",
    ),
    (
        "directory_module",
        {
            "main.fw": "import shapes\nimport shapes.{circle, square.*}\nprint shapes.count(), circle.area(2), side()",
            "shapes/main.fw": "function count() returns int\n    return 2\nend",
            "shapes/circle.fw": "function area(int r) returns int\n    return 3 * r * r\nend",
            "shapes/square.fw": "function side() returns int\n    return 4\nend",
        },
        "2 12 4\n",
    ),
    (
        "prelude_shadowed",
        {
            "main.fw": "import geometry.*\nprint vector2(1, 2).sum(), vector3(1, 2, 3)\nvar v = <vector3 x=1>\nprint v",
            "geometry.fw": "class vector2\n    int a\n    int b\n    function sum() returns int\n        return this.a + this.b\n    end\nend",
        },
        "3 <vector3 x=1 y=2 z=3>\n<vector3 x=1 y=0 z=0>\n",
    ),
])
MODULE_ERRORS.extend([
    ("relative_missing_suggests", {"main.fw": "import .helprs", "helpers.fw": ""}, "did you mean '.helpers'?"),
    ("missing_suggests", {"main.fw": "import helprs", "helpers.fw": ""}, "did you mean 'helpers'?"),
    ("relative_missing_path", {"main.fw": "import ..nowhere"}, "module '..nowhere' not found (looked for"),
])


if __name__ == "__main__":
    unittest.main(verbosity=2)
