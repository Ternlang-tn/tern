# Part of ternc, the Tern compiler. See compiler/__init__.py for the layout.

class CompileError(Exception):
    def __init__(self, line, msg, file=None):
        super().__init__(msg)
        self.line = line
        self.msg = msg
        self.file = file
