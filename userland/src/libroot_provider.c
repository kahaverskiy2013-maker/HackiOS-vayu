/* Fixed-path Rootless v2 provider for this HackiOS port.
 * This system always installs its bootstrap at /var/jb and has no randomized root.
 */
const char *libroot_get_root_prefix(void) { return ""; }
const char *libroot_get_jbroot_prefix(void) { return "/var/jb"; }
const char *libroot_get_boot_uuid(void) { return "00000000-0000-0000-0000-000000000000"; }
