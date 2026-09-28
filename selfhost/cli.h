// C helpers for the `tern` command (selfhost/ternc.tn): what Tern's std doesn't cover yet.
#include <stdint.h>

int64_t tern_cli_find_root(void);
void tern_cli_eprint(const char* s);
int64_t tern_cli_setenv(const char* name, const char* value);
int64_t tern_cli_unsetenv(const char* name);
int64_t tern_cli_mkdtemp(void);
const char* tern_cli_hash(const char* s);
const char* tern_cli_stamp(const char* path);
int64_t tern_cli_is_dir(const char* path);
const char* tern_cli_exe(void);
const char* tern_cli_cwd(void);
