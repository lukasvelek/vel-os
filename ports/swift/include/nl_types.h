#pragma once
// message catalogs: none on VEL OS
typedef void *nl_catd;
typedef int nl_item;
#define NL_SETD 1
#define NL_CAT_LOCALE 1
static inline nl_catd catopen(const char *name, int flag) { (void)name; (void)flag; return (nl_catd)-1; }
static inline char *catgets(nl_catd d, int set, int msg, const char *text) { (void)d; (void)set; (void)msg; return (char *)text; }
static inline int catclose(nl_catd d) { (void)d; return -1; }
