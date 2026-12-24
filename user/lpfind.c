// lpfind (M43): the printers on this network that need no driver (IPP Everywhere, AirPrint), found with DNS-SD: "URI<Tab>NAME" a line,
// the URI for lp -d. libvui's print dialog lists them.
#include "mdns.h"

int main(void)
{
    static struct mdns_found f[32];
    int n = mdns_browse("_ipp._tcp.local", f, 32, 1600), shown = 0;
    for (int i = 0; i < n; i++)
    {
        char path[128], types[256];
        if (f[i].port == 0 || f[i].address[0] == '\0')
            continue;
        mdns_txt(&f[i], "rp", path, sizeof(path));
        if (mdns_txt(&f[i], "pdl", types, sizeof(types)) && strstr(types, "application/pdf") == NULL)
            continue; // lp sends PDF
        printf("ipp://%s:%d/%s\t%s\n", f[i].address, f[i].port, path, f[i].name);
        shown++;
    }
    return shown ? 0 : 1;
}
