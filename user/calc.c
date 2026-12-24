// Calculator (M37f): a display and a keypad; the keys type too (digits, + - * / ( ) . , Enter or = for the result,
// Backspace, Esc clears). Arithmetic with the usual precedence, brackets and a leading minus, in doubles.
// calc --selftest checks the evaluator (make test).
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <velos/vui.h>

// ---- the evaluator: expr = term {(+|-) term}, term = factor {(*|/) factor}, factor = [-] (number | "(" expr ")") ----

static const char *at;
static bool bad;

static double expr(void);

static void skip(void) { while (*at == ' ') at++; }

static double factor(void)
{
    skip();
    if (*at == '-')
        return at++, -factor();
    if (*at == '(')
    {
        at++;
        double v = expr();
        skip();
        if (*at++ != ')')
            bad = true;
        return v;
    }
    char *end;
    double v = strtod(at, &end);
    if (end == at)
        bad = true;
    at = end;
    return v;
}

static double term(void)
{
    double v = factor();
    for (skip(); *at == '*' || *at == '/'; skip())
    {
        char op = *at++;
        double r = factor();
        v = op == '*' ? v * r : v / r;
    }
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

// the text's value into out ("Error" for a mistake or a division by zero)
static void evaluate(const char *text, char *out, size_t n)
{
    at = text;
    bad = false;
    double v = expr();
    skip();
    if (bad || *at || !isfinite(v))
        snprintf(out, n, _("Error"));
    else
        snprintf(out, n, "%.12g", v);
}

// ---- the window ----

static vui_widget *display;
static char text[128];

static void show(void) { vui_label_set_text(display, text[0] ? text : "0"); }

static void press(const char *key)
{
    size_t n = strlen(text);
    if (strcmp(key, "C") == 0)
        text[0] = '\0';
    else if (strcmp(key, "⌫") == 0)
        text[n ? n - 1 : 0] = '\0';
    else if (strcmp(key, "=") == 0)
    {
        char result[64];
        evaluate(text, result, sizeof(result));
        snprintf(text, sizeof(text), "%s", strcmp(result, "Error") == 0 ? "" : result);
        if (strcmp(result, "Error") == 0)
        {
            vui_label_set_text(display, _("Error"));
            return;
        }
    }
    else if (strcmp(text, "Error") != 0 && n + strlen(key) < sizeof(text))
        strcat(text, key);
    show();
}

static void on_key_button(vui_widget *w, void *key) { (void)w; press(key); }

static void on_key(vui_window *win, const struct vui_event *e, void *ctx)
{
    (void)win, (void)ctx;
    if (e->key == VUI_KEY_ENTER)
        press("=");
    else if (e->key == VUI_KEY_BACKSPACE)
        press("⌫");
    else if (e->key == VUI_KEY_ESC)
        press("C");
    else if (e->ch && strchr("0123456789+-*/().", e->ch))
    {
        char k[2] = { (char)e->ch, 0 };
        press(k);
    }
    else if (e->ch == ',')
        press(".");
    else if (e->ch == '=')
        press("=");
}

static int selftest(void)
{
    static const char *const cases[][2] = { { "2+3*4", "14" }, { "(2+3)*4", "20" }, { "-3+10/4", "-0.5" }, { "1/0", "Error" },
                                            { "2*(3", "Error" }, { "0.1+0.2", "0.3" }, { "--2", "2" }, { "", "Error" } };
    int failed = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        char out[64];
        evaluate(cases[i][0], out, sizeof(out));
        if (strcmp(out, cases[i][1]) != 0)
            printf("calc-selftest: %s gave %s, not %s\n", cases[i][0], out, cases[i][1]), failed++;
    }
    printf(failed ? "calc-selftest: %d failed\n" : "calc-selftest: ok\n", failed);
    return failed != 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--selftest") == 0)
        return selftest();
    vui_window *win = vui_window_new(_("Calculator"), 0, 0);
    if (win == NULL)
        return 1;
    vui_widget *root = vui_root(win);
    display = vui_label(root, "0");
    static const char *const keys[5][4] = { { "C", "(", ")", "⌫" }, { "7", "8", "9", "/" }, { "4", "5", "6", "*" },
                                            { "1", "2", "3", "-" }, { "0", ".", "=", "+" } };
    for (int r = 0; r < 5; r++)
    {
        vui_widget *row = vui_hbox(root);
        for (int c = 0; c < 4; c++)
        {
            vui_widget *b = vui_button(row, keys[r][c], on_key_button, (void *)keys[r][c]);
            vui_expand(b);
            b->flags &= ~VUI_FOCUSABLE; // Enter is =, not the key last clicked
            if (strcmp(keys[r][c], "=") == 0)
                vui_button_set_default(b);
        }
    }
    vui_on_key(win, on_key, NULL);
    return vui_run(win);
}
