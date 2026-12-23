// C helpers for the Tern language server (selfhost/lsp.tn): stdio framing.
#include <stdint.h>

int64_t lsp_read_header(void);
char* lsp_read_body(int64_t n);
void lsp_write(const char* body);
void lsp_log(const char* s);
