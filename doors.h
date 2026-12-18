// ix/routerfw's doors (kb ix-doors-declared-in-c-generated-at-build; ix/decl's decl_doors.h): what it reaches
// outside ix. The build makes the only code that calls them (<routerfw_doors.h>), and ix.exe says them in its record.
// What the router itself fetches (its curl over SSH) is the router's, not ix's.
#define ROUTERFW_DOORS(IN, OUT, KEEPS)                                                                             \
    OUT(merlin, "https://www.asuswrt-merlin.net", DECL_DOOR_ANONYMOUS,                                             \
        "Asuswrt-Merlin's download page: the router's newest firmware, its version and SHA-256")                   \
    OUT(sourceforge, "https://sourceforge.net https://*.sourceforge.net", DECL_DOOR_ANONYMOUS,                     \
        "the firmware image itself, from Merlin's SourceForge project, which sends it on to its downloads host "   \
        "and a mirror there, "                                                                                     \
        "checked by the SHA-256 the download page lists")
