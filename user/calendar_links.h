// The Calendar's other calendars (v1.1.0), read-only: links to iCalendar files, and a country's public holidays.
// calendar --refresh downloads them into the events' folder (events.h), as link-ID.ics and holidays-CZ.ics; the Calendar runs
// it when it starts, and the panel once an hour. ~/.config/calendar-links has a line for each link: its id, address and name,
// with tabs between. An address is often a secret (whoever has it can read the calendar), so nobody else can read the file,
// and it isn't among fetch's arguments, which everybody sees.
// Included by calendar.c only.
#include <errno.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <velos/settings.h>
#include "json.h"

#define LINKS 20
#define HOLIDAYS_URL "https://nagerholidays.com/api/v4/Holidays/%s/%d" // their terms: free for private use
#define HOLIDAYS_DAYS 30 // how old they may get

struct link { char id[20], url[1024], name[64]; };
static struct link links[LINKS];
static int nlinks;

static const struct { char code[3]; const char *name; } countries[] = {
    { "AL", N_("Albania") }, { "AD", N_("Andorra") }, { "AT", N_("Austria") }, { "BY", N_("Belarus") }, { "BE", N_("Belgium") }, { "BA", N_("Bosnia and Herzegovina") },
    { "BG", N_("Bulgaria") }, { "HR", N_("Croatia") }, { "CY", N_("Cyprus") }, { "CZ", N_("Czechia") }, { "DK", N_("Denmark") }, { "EE", N_("Estonia") },
    { "FO", N_("Faroe Islands") }, { "FI", N_("Finland") }, { "FR", N_("France") }, { "DE", N_("Germany") }, { "GI", N_("Gibraltar") }, { "GR", N_("Greece") },
    { "GG", N_("Guernsey") }, { "HU", N_("Hungary") }, { "IS", N_("Iceland") }, { "IE", N_("Ireland") }, { "IM", N_("Isle of Man") }, { "IT", N_("Italy") },
    { "JE", N_("Jersey") }, { "LV", N_("Latvia") }, { "LI", N_("Liechtenstein") }, { "LT", N_("Lithuania") }, { "LU", N_("Luxembourg") }, { "MT", N_("Malta") },
    { "MD", N_("Moldova") }, { "MC", N_("Monaco") }, { "ME", N_("Montenegro") }, { "NL", N_("Netherlands") }, { "MK", N_("North Macedonia") }, { "NO", N_("Norway") },
    { "PL", N_("Poland") }, { "PT", N_("Portugal") }, { "RO", N_("Romania") }, { "RU", N_("Russia") }, { "SM", N_("San Marino") }, { "RS", N_("Serbia") },
    { "SK", N_("Slovakia") }, { "SI", N_("Slovenia") }, { "ES", N_("Spain") }, { "SE", N_("Sweden") }, { "CH", N_("Switzerland") }, { "TR", N_("Türkiye") },
    { "UA", N_("Ukraine") }, { "GB", N_("United Kingdom") }, { "US", N_("United States") }, { "VA", N_("Vatican City") } };

// the names come in English; the ones that have a translation, for tools/po-check.py:
// N_("New Year's Day") N_("Epiphany") N_("Good Friday") N_("Easter Sunday") N_("Easter Monday") N_("Labour Day") N_("Liberation Day")
// N_("Saints Cyril and Methodius Day") N_("St. Cyril and Methodius Day") N_("Jan Hus Day") N_("St. Wenceslas Day") N_("Independent Czechoslovak State Day")
// N_("Struggle for Freedom and Democracy Day") N_("Christmas Eve") N_("Christmas Day") N_("St. Stephen's Day") N_("Ascension Day") N_("Whit Monday")
// N_("Pentecost") N_("Corpus Christi") N_("Assumption Day") N_("All Saints' Day") N_("Constitution Day") N_("Independence Day") N_("Reformation Day")

static bool holiday_source(const char *source) { return strncmp(source, "holidays-", 9) == 0; }

static const char *event_title(const struct event *e)
{
    return holiday_source(e->source) && e->title[0] ? _(e->title) : e->title;
}

// ---- the list of links ----

static const char *links_path(char *buf, size_t size)
{
    const char *home = getenv("HOME");
    return home && snprintf(buf, size, "%s/.config/calendar-links", home) < (int)size ? buf : NULL;
}

static void links_load(void)
{
    char path[512], line[sizeof(struct link) + 8];
    FILE *f = links_path(path, sizeof(path)) ? fopen(path, "re") : NULL;
    nlinks = 0;
    while (f && nlinks < LINKS && fgets(line, sizeof(line), f))
    {
        line[strcspn(line, "\r\n")] = '\0';
        char *url = strchr(line, '\t'), *name = url ? strchr(url + 1, '\t') : NULL;
        if (name == NULL)
            continue;
        *url++ = *name++ = '\0';
        if (strchr(line, '/')) // it becomes a file's name
            continue;
        struct link *l = &links[nlinks];
        if (snprintf(l->id, sizeof(l->id), "%s", line) < (int)sizeof(l->id) && snprintf(l->url, sizeof(l->url), "%s", url) < (int)sizeof(l->url))
            snprintf(l->name, sizeof(l->name), "%s", name), nlinks++;
    }
    if (f)
        fclose(f);
}

static bool links_save(void)
{
    char path[512], tmp[520];
    if (links_path(path, sizeof(path)) == NULL)
        return false;
    *strrchr(path, '/') = '\0', mkdir(path, 0755), links_path(path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.new", path);
    unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (f == NULL)
        return false;
    for (int i = 0; i < nlinks; i++)
        fprintf(f, "%s\t%s\t%s\n", links[i].id, links[i].url, links[i].name);
    bool ok = !ferror(f);
    if (fclose(f) != 0 || !ok || rename(tmp, path) != 0)
        return unlink(tmp), false;
    return true;
}

// what was typed, as an address: webcal:// is https://. false: it isn't one
static bool link_url(const char *s, char *out, size_t size)
{
    s += strspn(s, " ");
    int n = strncasecmp(s, "webcal://", 9) == 0 ? snprintf(out, size, "https://%s", s + 9)
          : strncasecmp(s, "https://", 8) == 0 || strncasecmp(s, "http://", 7) == 0 ? snprintf(out, size, "%s", s) : -1;
    if (n < 0 || n >= (int)size)
        return false;
    while (n > 0 && out[n - 1] == ' ')
        out[--n] = '\0';
    const char *host = strstr(out, "://") + 3;
    for (const char *c = out; *c; c++)
        if ((unsigned char)*c <= ' ' || *c == 0x7F)
            return false;
    return *host && *host != '/';
}

static const char *link_file(const struct link *l, char *buf, size_t size)
{
    char name[40];
    snprintf(name, sizeof(name), "link-%s.ics", l->id);
    return events_folder(buf, size, name);
}

// ---- calendar --refresh ----

static char *download(const char *url) // the page, or NULL
{
    int p[2];
    if (pipe(p) < 0)
        return NULL;
    pid_t pid = fork();
    if (pid == 0)
    {
        dup2(p[1], 1);
        close(p[0]), close(p[1]);
        setenv("FETCH_URL", url, 1);
        execl("/bin/fetch", "fetch", "-", (char *)NULL);
        _exit(127);
    }
    close(p[1]);
    size_t len = 0, size = 65536;
    char *text = pid > 0 ? malloc(size) : NULL;
    ssize_t n = 0;
    while (text && len < ICS_MOST && (n = read(p[0], text + len, size - len - 1)) != 0)
    {
        if (n < 0 && errno != EINTR)
            break;
        len += n > 0 ? (size_t)n : 0;
        if (len + 1 == size)
        {
            char *more = realloc(text, size *= 2);
            if (more == NULL)
                free(text);
            text = more;
        }
    }
    close(p[0]); // one that is too long ends with this
    int status = 1;
    if (pid > 0)
        waitpid(pid, &status, 0);
    if (text == NULL || n != 0 || status != 0 || len >= ICS_MOST)
        return free(text), NULL;
    text[len] = '\0';
    return text;
}

static bool link_refresh(const struct link *l)
{
    char path[512], tmp[540], *text = download(l->url);
    if (text == NULL || link_file(l, path, sizeof(path)) == NULL || strstr(text, "BEGIN:VCALENDAR") == NULL)
        return free(text), false;
    char *old = file_text(path);
    bool ok = old && strcmp(old, text) == 0; // the same: nobody has to read it again
    free(old);
    if (!ok)
    {
        snprintf(tmp, sizeof(tmp), "%s.%d", path, getpid());
        FILE *f = fopen(tmp, "w");
        ok = f && fputs(text, f) >= 0;
        ok = f && fclose(f) == 0 && ok && rename(tmp, path) == 0;
        if (!ok)
            unlink(tmp);
    }
    free(text);
    return ok;
}

// the public ones of the answer become events of that file; how many, -1: it isn't one
static int holidays_take(const char *text, const char *source)
{
    struct json *all = json_parse(text);
    if (all == NULL || all->type != J_ARRAY)
        return json_free(all), -1;
    int n = 0;
    for (const struct json *h = all->child; h; h = h->next)
    {
        const char *date = NULL, *name = NULL;
        const struct json *where = NULL;
        bool public = false;
        for (const struct json *j = h->type == J_OBJECT ? h->child : NULL; j; j = j->next)
            if (strcmp(j->key, "date") == 0 && j->type == J_STRING)
                date = j->text;
            else if (strcmp(j->key, "name") == 0 && j->type == J_STRING)
                name = j->text;
            else if (strcmp(j->key, "subdivisionCodes") == 0 && j->type == J_ARRAY)
                where = j->child;
            else if (strcmp(j->key, "holidayTypes") == 0 && j->type == J_ARRAY)
                for (const struct json *t = j->child; t; t = t->next)
                    public |= t->type == J_STRING && strcmp(t->text, "Public") == 0;
        char digits[9] = "", place[160] = "", uid[80];
        if (!public || date == NULL || name == NULL || strlen(date) != 10)
            continue;
        snprintf(digits, sizeof(digits), "%.4s%.2s%.2s", date, date + 5, date + 8);
        long at;
        bool all_day, utc;
        if (!ics_when(digits, &at, &all_day, &utc))
            continue;
        for (; where; where = where->next) // only there: "SCT, WLS"
            if (where->type == J_STRING)
                snprintf(place + strlen(place), sizeof(place) - strlen(place), "%s%s", place[0] ? ", " : "", strchr(where->text, '-') ? strchr(where->text, '-') + 1 : where->text);
        struct event *e = event_add();
        if (e == NULL)
            break;
        snprintf(uid, sizeof(uid), "%s-%d@%.20s", digits, n++, source);
        e->uid = strdup(uid), e->title = strdup(name), e->place = strdup(place), e->source = strdup(source);
        e->start = at, e->length = DAY_MIN, e->all_day = true;
        if (!e->uid || !e->title || !e->place || !e->source)
            event_free(e), nevents--;
    }
    json_free(all);
    return n;
}

static bool holidays_refresh(const char *country)
{
    char path[512], source[24];
    struct stat st;
    snprintf(source, sizeof(source), "holidays-%s.ics", country);
    if (events_folder(path, sizeof(path), source) == NULL)
        return false;
    if (stat(path, &st) == 0 && time(NULL) - st.st_mtime < HOLIDAYS_DAYS * 86400L && time(NULL) >= st.st_mtime)
        return true;
    int year, month, day;
    day_date(floor_div(wall_time(time(NULL)), DAY_MIN), &year, &month, &day);
    events_clear();
    for (int y = year - 1; y <= year + 2; y++)
    {
        char url[128];
        snprintf(url, sizeof(url), HOLIDAYS_URL, country, y);
        char *text = download(url);
        int n = text ? holidays_take(text, source) : -1;
        free(text);
        if (n < 0)
            return false;
    }
    return events_save(source);
}

static void old_files(const char *country) // of links and countries that were removed
{
    char path[512];
    DIR *d = events_folder(path, sizeof(path), "") ? opendir(path) : NULL;
    for (struct dirent *f; d && (f = readdir(d));)
    {
        bool keep = !holiday_source(f->d_name) && strncmp(f->d_name, "link-", 5) != 0;
        if (holiday_source(f->d_name))
            keep = country[0] && strncmp(f->d_name + 9, country, 2) == 0;
        for (int i = 0; i < nlinks && !keep; i++)
        {
            size_t n = strlen(links[i].id);
            keep = strncmp(f->d_name, "link-", 5) == 0 && strncmp(f->d_name + 5, links[i].id, n) == 0 && f->d_name[5 + n] == '.';
        }
        if (!keep && events_folder(path, sizeof(path), f->d_name))
            unlink(path);
    }
    if (d)
        closedir(d);
}

static bool country_known(const char *code)
{
    for (size_t i = 0; i < sizeof(countries) / sizeof(countries[0]); i++)
        if (strcmp(countries[i].code, code) == 0)
            return true;
    return false;
}

static int refresh_all(void) // 0, or 1: some couldn't be read
{
    char path[512], country[8];
    bool ok = true;
    events_folder_make();
    if (events_folder(path, sizeof(path), EVENTS_STAMP))
        close(open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)); // when it was tried last, for the panel
    links_load();
    vel_setting("holidays", country, sizeof(country), "");
    if (!country_known(country))
        country[0] = '\0';
    old_files(country);
    for (int i = 0; i < nlinks; i++)
        ok = link_refresh(&links[i]) && ok;
    if (country[0])
        ok = holidays_refresh(country) && ok;
    return !ok;
}
