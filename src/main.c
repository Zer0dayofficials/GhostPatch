#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <ps5/kernel.h>

#include "cr_log.h"
#include "version.h"
#include "web.h"

#define SHELLCORE_AUTHID 0x4801000000000013ULL

int main(void)
{
    cr_mkdirs(CR_DATA_DIR);
    cr_mkdirs(CR_DATA_DIR "/patches/xml_prospero");
    cr_mkdirs(CR_DATA_DIR "/patches/xml");
    cr_log("CheatRunner-ng %s starting (fw 0x%08x)", CR_VERSION, kernel_get_fw_version());
    int auth = kernel_set_ucred_authid(-1, SHELLCORE_AUTHID);
    if (auth) cr_log("shellcore authid failed: 0x%x", auth);

    if (cr_web_serve() != 0) {
        cr_log("web server could not start; exiting");
        return 1;
    }
    return 0;
}
