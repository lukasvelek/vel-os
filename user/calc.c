// Calculator (M37f): a display and a keypad; the keys type too (digits, + - * / ( ) . , Enter or = for the result,
// Backspace, Esc clears). Arithmetic with the usual precedence, brackets and a leading minus, in doubles. = once more
// does the last operation again. The Scientific switch adds powers, roots, trigonometry, logarithms, π, e and !, whose
// names can be typed as well (sin, asin, ln, log, sqrt, cbrt, pi).
// calc --selftest checks the evaluator and the keys (make test).
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <velos/theme.h>
#include <velos/vui.h>

// ---- the evaluator ----
// expr = term {(+|-) term}, term = unary {(*|/) unary | power}, unary = (-|+) unary | power, power = postfix ["^" unary],
// postfix = primary {"!"}, primary = number | "(" expr ")" | π | e | function primary. So -2^2 is -4, 2^3^2 is 2^9 and
// 2π is 2*π. An exponent is a capital E ("1E+20"): 2e+1 is 2*e+1.

static const char *at;
static bool bad;
static bool radians;

static double expr(void);
static double unary(void);

static void skip(void) { while (*at == ' ') at++; }

static double number(void)
{
    char digits[128], *end;
    size_t n = strspn(at, "0123456789.");
    if (n && at[n] == 'E')
    {
        size_t sign = n + 1 + (at[n + 1] == '+' || at[n + 1] == '-'), exponent = strspn(at + sign, "0123456789");
        if (exponent)
            n = sign + exponent;
    }
    snprintf(digits, sizeof(digits), "%.*s", (int)n, at);
    double v = strtod(digits, &end);
    if (end == digits || *end)
        bad = true;
    at += n;
    return v;
}

// a sine or cosine of x that is only the rounding error of x is 0: sin(180°), cos(π/2)
static double zero_near(double v, double x) { return fabs(v) <= 2 * DBL_EPSILON * fabs(x) ? 0 : v; }

enum { PI, E, SIN, COS, TAN, ASIN, ACOS, ATAN, LN, LOG, SQRT, CBRT };
static const struct { const char *name; int what; } names[] = {
    { "π", PI }, { "pi", PI }, { "asin", ASIN }, { "acos", ACOS }, { "atan", ATAN }, { "sin", SIN }, { "cos", COS }, { "tan", TAN },
    { "ln", LN }, { "log", LOG }, { "√", SQRT }, { "sqrt", SQRT }, { "∛", CBRT }, { "cbrt", CBRT }, { "e", E },
};

static double primary(void)
{
    skip();
    if (*at == '(')
    {
        at++;
        double v = expr();
        skip();
        if (*at != ')')
            bad = true;
        else
            at++;
        return v;
    }
    size_t i = 0, count = sizeof(names) / sizeof(names[0]);
    while (i < count && strncmp(at, names[i].name, strlen(names[i].name)) != 0)
        i++;
    if (i == count)
        return number();
    at += strlen(names[i].name);
    if (names[i].what == PI || names[i].what == E)
        return names[i].what == PI ? M_PI : M_E;
    double x = primary(), unit = radians ? 1 : M_PI / 180, v = 0;
    switch (names[i].what)
    {
        case SIN: v = zero_near(sin(x * unit), x * unit); break;
        case COS: v = zero_near(cos(x * unit), x * unit); break;
        case TAN: v = zero_near(sin(x * unit), x * unit) / zero_near(cos(x * unit), x * unit); break;
        case ASIN: v = asin(x) / unit; break;
        case ACOS: v = acos(x) / unit; break;
        case ATAN: v = atan(x) / unit; break;
        case LN: v = log(x); break;
        case LOG: v = log10(x); break;
        case SQRT: v = sqrt(x); break;
        case CBRT: v = cbrt(x); break;
    }
    if (!isfinite(v)) // here, or atan(tan(90)) would be 90
        bad = true;
    return v;
}

static double postfix(void)
{
    double v = primary();
    for (skip(); *at == '!'; skip())
    {
        at++;
        if (!(v >= 0 && v <= 170) || v != floor(v)) // 171! is more than a double holds
        {
            bad = true;
            return 0;
        }
        double product = 1;
        for (int i = 2; i <= (int)v; i++)
            product *= i;
        v = product;
    }
    return v;
}

static double power(void)
{
    double v = postfix();
    skip();
    if (*at == '^')
        at++, v = pow(v, unary());
    return v;
}

static double unary(void)
{
    skip();
    if (*at == '-')
        return at++, -unary();
    if (*at == '+')
        return at++, unary();
    return power();
}

static double term(void)
{
    double v = unary();
    for (skip(); *at == '*' || *at == '/' || *at == '(' || (*at >= 'a' && *at <= 'z') || (*at & 0x80); skip())
    {
        char op = *at;
        if (op == '*' || op == '/')
            at++;
        double r = op == '*' || op == '/' ? unary() : power();
        v = op == '/' ? v / r : v * r;
        if (bad)
            break;
    }
    if (!isfinite(v)) // here, or 1/(1/0) would be 0
        bad = true;
    return v;
}

static double expr(void)
{
    double v = term();
    for (skip(); *at == '+' || *at == '-'; skip())
    {
        char op = *at++;
        double r = term();
        v = op == '+' ? v + r : v - r;
    }
    return v;
}

// the text's value into out; false for a mistake or a division by zero
static bool evaluate(const char *text, char *out, size_t n)
{
    at = text;
    bad = false;
    double v = expr();
    skip();
    if (bad || *at || !isfinite(v))
        return false;
    snprintf(out, n, "%.12G", v == 0 ? 0 : v); // no "-0"
    return true;
}

// the last operator outside brackets that has a value before it, with what follows: "*4" of "2+3*4"; "" if there is none
static const char *last_operation(const char *text)
{
    const char *last = "";
    char before = '\0'; // the character before, without spaces
    int depth = 0;
    for (const char *s = text; *s; s++)
    {
        depth += (*s == '(') - (*s == ')');
        if (depth == 0 && strchr("+-*/^", *s) && before && !strchr("+-*/^(E", before))
            last = s;
        if (*s != ' ')
            before = *s;
    }
    return last;
}

// ---- the window ----

static vui_widget *panel, *display, *science, *angle;
static char text[128];
static char again[128]; // what = does to the result on the display
static bool result;     // the text is one, as = left it
static char shown[2 * sizeof(text)]; // the display's

static void group(const char *s, char *out) // "12345.67" is shown as "12 345.67"; out holds twice as much as s
{
    for (bool fraction = false; *s;)
    {
        int n = (int)strspn(s, "0123456789");
        for (int i = n; i > 0; i--)
        {
            *out++ = *s++;
            if (!fraction && i > 1 && i % 3 == 1)
                *out++ = ' ';
        }
        fraction = *s == '.';
        if (*s)
            *out++ = *s++;
    }
    *out = '\0';
}

static void show(void)
{
    char grouped[sizeof(shown)];
    const char *s = grouped;
    group(text[0] ? text : "0", grouped);
    snprintf(shown, sizeof(shown), "%s", s);
    while (panel->w > 0 && *s && vui_text_width_as(VUI_KEYCAP, shown, 999) > panel->w - 2 * 12) // too long: its end, where it is typed
    {
        do
            s++;
        while ((*s & 0xC0) == 0x80 || *s == ' ');
        snprintf(shown, sizeof(shown), "…%s", s);
    }
    vui_label_set_text(display, shown);
    vui_label_look(display, vui_text_width_as(VUI_CLOCK, shown, 999) > panel->w - 2 * 12 ? VUI_KEYCAP : VUI_CLOCK, VUI_COLOUR(text_strong));
}

static void equals(void)
{
    char sum[sizeof(text) + sizeof(again) + 2], value[64];
    if (result && again[0])
        snprintf(sum, sizeof(sum), "(%s)%s", text, again);
    else
    {
        snprintf(sum, sizeof(sum), "%s", text);
        snprintf(again, sizeof(again), "%s", last_operation(text));
    }
    result = evaluate(sum, value, sizeof(value));
    snprintf(text, sizeof(text), "%s", result ? value : "");
    if (result)
        show();
    else
        vui_label_set_text(display, strcpy(shown, "Error")); // in every language
}

static void backspace(void)
{
    size_t n = strlen(text);
    bool call = n && text[n - 1] == '(';
    while (n && (text[n - 1] & 0xC0) == 0x80) // the rest of a π
        n--;
    n -= n > 0;
    while (call && n && text[n - 1] >= 'a' && text[n - 1] <= 'z') // "sin(" is one key
        n--;
    text[n] = '\0';
}

static void press(const char *key)
{
    if (strcmp(key, "=") == 0)
    {
        equals();
        return;
    }
    size_t n = strlen(text);
    if (strcmp(key, "C") == 0)
        text[0] = '\0';
    else if (strcmp(key, "⌫") == 0)
        backspace();
    else if (result && text[0] == '-' && (key[0] == '^' || key[0] == '!') && n + strlen(key) + 2 < sizeof(text))
    {
        char value[sizeof(text)]; // the power of the whole result: (-4)^2
        strcpy(value, text);
        snprintf(text, sizeof(text), "(%s)%s", value, key);
    }
    else if (n + strlen(key) < sizeof(text))
        strcat(text, key);
    result = false;
    show();
}

static void on_key_button(vui_widget *w, void *key) { (void)w; press(key); }

static void on_key(vui_window *win, const struct vui_event *e, void *ctx)
{
    (void)win, (void)ctx;
    char k[2] = { (char)e->ch, 0 };
    if (e->key == VUI_KEY_ENTER)
        press("=");
    else if (e->key == VUI_KEY_BACKSPACE)
        press("⌫");
    else if (e->key == VUI_KEY_ESC)
        press("C");
    else if (e->ch <= 0 || e->ch > 127 || (e->mods & (VUI_CTRL | VUI_ALT)))
        return;
    else if (strchr("0123456789+-*/().=", e->ch))
        press(k);
    else if (e->ch == ',')
        press(".");
    else if (!(science->flags & VUI_HIDDEN) && ((e->ch >= 'a' && e->ch <= 'z') || strchr("^!E", e->ch)))
        press(k);
}

static void on_science(vui_widget *w, void *ctx)
{
    (void)ctx;
    science->flags ^= VUI_HIDDEN;
    vui_window_fit(w->win);
}

static void on_angle(vui_widget *w, void *ctx)
{
    (void)ctx;
    radians = !radians;
    vui_button_set_text(w, radians ? "rad" : "deg");
}

struct key { const char *label, *types; }; // types: NULL is the label itself

static void add_keys(vui_widget *parent, const struct key *keys, int n) // four in a row
{
    vui_widget *row = NULL;
    for (int i = 0; i < n; i++)
    {
        if (i % 4 == 0)
        {
            row = vui_hbox(parent);
            vui_box_set(row, 0, 7); // nine rows have to fit above the dock
        }
        bool unit = strcmp(keys[i].label, "deg") == 0;
        vui_widget *b = vui_button(row, keys[i].label, unit ? on_angle : on_key_button, (void *)(keys[i].types ? keys[i].types : keys[i].label));
        vui_button_key(b, i % 4 == 3 && n == 20 ? VUI_ORANGE : n != 20 || i < 3 ? VUI_COLOUR(control_off) : VUI_COLOUR(hover));
        b->flags &= ~VUI_FOCUSABLE; // Enter is =, not the key last clicked
        if (unit)
            angle = b, vui_tooltip(b, _("Angles in degrees or radians"));
    }
}

static int selftest(vui_window *win)
{
    static const char *const cases[][2] = {
        { "2+3*4", "14" }, { "(2+3)*4", "20" }, { "-3+10/4", "-0.5" }, { "1/0", "" }, { "2*(3", "" }, { "0.1+0.2", "0.3" }, { "--2", "2" },
        { "", "" }, { "1/(1/0)", "" }, { "1.2.3", "" }, { "-0", "0" }, { "10^20", "1E+20" }, { "1E+20/10", "1E+19" },
        { "-2^2", "-4" }, { "(-2)^2", "4" }, { "2^3^2", "512" }, { "2^-1", "0.5" }, { "(-8)^0.5", "" },
        { "√(16)", "4" }, { "sqrt 9+1", "4" }, { "√(-1)", "" }, { "∛(-8)", "-2" }, { "5!", "120" }, { "-3!", "-6" }, { "170!", "7.25741561531E+306" },
        { "171!", "" }, { "2.5!", "" }, { "2π", "6.28318530718" }, { "2e+1", "6.43656365692" }, { "1/2(4)", "2" }, { "log(1000)", "3" }, { "ln(e^2)", "2" },
        { "ln(0)", "" }, { "sin(30)", "0.5" }, { "2sin(30)^2", "0.5" }, { "cos(60)", "0.5" }, { "sin(180)", "0" }, { "sin(360000)", "0" }, { "cos(90)", "0" },
        { "tan(45)", "1" }, { "tan(90)", "" }, { "atan(tan(90))", "" }, { "asin(1)", "90" }, { "asin(2)", "" }, { "sin", "" }, { "foo(1)", "" } };
    static const struct { const char *keys, *shows; } typed[] = { // a key for each word
        { "2 * 2 =", "4" }, { "2 * 2 = =", "8" }, { "2 * 2 = = =", "16" }, { "2 + 3 * 4 = =", "56" }, { "1 0 - 2 * ( 3 + 1 ) = =", "8" },
        { "2 * - 3 = =", "18" }, { "9 - 2 ^2 = =", "25" }, { "7 = =", "7" }, { "- 5 = =", "-5" }, { "2 * 2 = + 1 = =", "6" }, { "2 * 2 = ⌫ 5 =", "5" },
        { "1 / 0 =", "Error" }, { "1 / 0 = 7", "7" }, { "2 * 2 = C 3 =", "3" }, { "0 - 4 = ^2", "(-4)^2" }, { "0 - 4 = ^2 =", "16" },
        { "2 * sin( ⌫", "2*" }, { "2 π ⌫", "2" }, { "( ⌫ ⌫", "0" },
        { "1 2 3 4 . 5 6 7 8 9", "1 234.56789" }, { "1 0 0 0 * 1 0 0 0 =", "1 000 000" }, { "1 0 0 0 - 1 2 3", "1 000-123" }, { "1 2 3 4 ⌫", "123" } };
    int failed = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        char out[64];
        if (!evaluate(cases[i][0], out, sizeof(out)))
            out[0] = '\0';
        if (strcmp(out, cases[i][1]) != 0)
            printf("calc-selftest: %s gave '%s', not '%s'\n", cases[i][0], out, cases[i][1]), failed++;
    }
    int height = 0;
    for (int on = 0; on < 2; on++) // the simple keypad, then the scientific one
    {
        if (on)
            on_science(science, NULL);
        vui_update(win);
        if (vui_cut_off(vui_root(win)) || vui_root(win)->h <= height)
            printf("calc-selftest: the keypad %d is laid out wrong\n", on), failed++;
        height = vui_root(win)->h;
    }
    for (size_t i = 0; i < sizeof(typed) / sizeof(typed[0]); i++)
    {
        char keys[64];
        snprintf(keys, sizeof(keys), "%s", typed[i].keys);
        press("C");
        for (char *k = strtok(keys, " "); k; k = strtok(NULL, " "))
            press(k);
        if (strcmp(shown, typed[i].shows) != 0)
            printf("calc-selftest: %s showed '%s', not '%s'\n", typed[i].keys, shown, typed[i].shows), failed++;
    }
    press("C");
    for (int i = 0; i < 100; i++) // more than fits: the end is seen
        press(i < 99 ? "1" : "2");
    if (strlen(text) != 100 || strncmp(shown, "…1", strlen("…1")) != 0 || shown[strlen(shown) - 1] != '2' || vui_text_width_as(VUI_KEYCAP, shown, 999) > panel->w - 2 * 12)
        printf("calc-selftest: a long line shows '%s'\n", shown), failed++;
    on_angle(angle, NULL);
    char out[64] = "";
    if (!evaluate("sin(π/2)+cos(π/2)+sin(π)", out, sizeof(out)) || strcmp(out, "1") != 0)
        printf("calc-selftest: radians gave '%s'\n", out), failed++;
    printf(failed ? "calc-selftest: %d failed\n" : "calc-selftest: ok\n", failed);
    return failed != 0;
}

int main(int argc, char **argv)
{
    vui_window *win = vui_window_new(_("Calculator"), 0, 0);
    if (win == NULL)
        return 1;
    vui_widget *bar = vui_toolbar(win), *root = vui_root(win);
    vui_expand(vui_gap(bar, 0));
    vui_tool(bar, _("Scientific"), "calc", on_science, NULL)->flags &= ~VUI_FOCUSABLE; // Enter is =
    panel = vui_hbox(root);
    vui_box_set(root, 12, 7);
    vui_box_set(panel, 4, 0);
    vui_box_least(panel, 62);
    vui_expand(vui_gap(panel, 0)); // the number is at the right
    display = vui_label(panel, "0");
    vui_label_look(display, VUI_CLOCK, VUI_COLOUR(text_strong));
    static const struct key more[] = { { "sin", "sin(" }, { "cos", "cos(" }, { "tan", "tan(" }, { "deg", NULL },
                                       { "asin", "asin(" }, { "acos", "acos(" }, { "atan", "atan(" }, { "^", NULL },
                                       { "ln", "ln(" }, { "log", "log(" }, { "√", "√(" }, { "∛", "∛(" },
                                       { "π", NULL }, { "e", NULL }, { "!", NULL }, { "x²", "^2" } };
    static const struct key keys[] = { { "C", NULL }, { "(", NULL }, { ")", NULL }, { "÷", "/" }, { "7", NULL }, { "8", NULL }, { "9", NULL }, { "×", "*" },
                                       { "4", NULL }, { "5", NULL }, { "6", NULL }, { "−", "-" }, { "1", NULL }, { "2", NULL }, { "3", NULL }, { "+", NULL },
                                       { "0", NULL }, { ".", NULL }, { "⌫", NULL }, { "=", NULL } };
    science = vui_vbox(root);
    vui_box_set(science, 0, 7);
    add_keys(science, more, sizeof(more) / sizeof(more[0]));
    science->flags |= VUI_HIDDEN;
    add_keys(root, keys, sizeof(keys) / sizeof(keys[0]));
    vui_on_key(win, on_key, NULL);
    if (argc > 1 && strcmp(argv[1], "--selftest") == 0)
        return selftest(win);
    return vui_run(win);
}
