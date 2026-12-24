/* F015 checked updates from a local manifest and package; rollback. */
#ifndef AA_CLI_UPDATE_H
#define AA_CLI_UPDATE_H
int aa_update_cmd(int ac, char **av);
int aa_uninstall_cmd(const char *state, int ac, char **av); /* removes the program; data kept unless --remove-data */
#endif
