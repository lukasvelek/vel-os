// mlibc's nl_types.h is empty, but libc++ expects message catalogs on every unix (std::messages).
// shortcut: there are no catalogs, catopen always fails; drop this once mlibc has them
#include_next <nl_types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void *nl_catd;
#define NL_CAT_LOCALE 1

static inline nl_catd catopen(const char *name, int flags) { (void)name; (void)flags; return (nl_catd)-1; }
static inline char *catgets(nl_catd cat, int set, int id, const char *s) { (void)cat; (void)set; (void)id; return (char *)s; }
static inline int catclose(nl_catd cat) { (void)cat; return -1; }

#ifdef __cplusplus
}
#endif
