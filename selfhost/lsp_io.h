// C helpers for the Tern language server (selfhost/lsp.tn): stdio framing and subprocesses.
#include <stdint.h>

int64_t lsp_read_header(void);
char* lsp_read_body(int64_t n);
void lsp_write(const char* body);
char* lsp_capture(const char* cmd);
char* lsp_cwd(void);
void lsp_log(const char* s);
