# Part of ternc, the Tern compiler. See compiler/__init__.py for the layout.
import glob
import os
import platform
import shutil
import subprocess
import sys

# ============================================================== targets
#
# Where the generated C is compiled for, and how the result is run. Every target but
# `native` uses the portable runtime (heap found through thread-local storage, heap
# region placed wherever the OS allows).
#
#   native      this machine (the fast runtime: heaps at the bottom of aligned stacks)
#   wasm        WebAssembly + WASI (Node, browsers, wasmtime); one thread, no SQLite / web server
#   ios         iPhone / iPad (arm64); ios-sim: the iOS Simulator on this Mac
#   android     Android arm64 (NDK); no SQLite


class TargetError(Exception):
    pass


def first_existing(*paths):
    for p in paths:
        if p and os.path.exists(p):
            return p
    return None


def brew_prefix(formula):
    for base in ('/opt/homebrew/opt', '/usr/local/opt'):
        p = os.path.join(base, formula)
        if os.path.isdir(p):
            return p
    return None


class Target:
    name = 'native'
    portable = False
    features = {'sqlite', 'http', 'threads'}
    exe_ext = ''

    def modes(self):
        return ['TERN_PORTABLE'] if self.portable else []

    def cc(self):
        return [os.environ.get('CC', 'clang')]

    def cflags(self, kind):
        if kind == 'exe':
            return ['-mcpu=native'] if platform.machine() in ('arm64', 'aarch64') else ['-march=native']
        return []                         # a library may be shipped to other machines

    def libs(self, uses_sqlite, kind='exe'):
        return ['-lm', '-lpthread'] + (['-lsqlite3'] if uses_sqlite else [])

    def shared_ext(self):
        return '.dylib' if sys.platform == 'darwin' else '.so'

    def ar(self):
        return ['ar']

    def run(self, binary, args):
        return subprocess.run([binary] + args).returncode


class Wasm(Target):
    name = 'wasm'
    portable = True
    features = set()
    exe_ext = '.wasm'

    def toolchain(self):
        """(clang, sysroot, resource dir or None, wasm-ld). A wasi-sdk install (WASI_SDK_PATH)
        or Homebrew's llvm + lld + wasi-libc + wasi-runtimes."""
        sdk = os.environ.get('WASI_SDK_PATH') or first_existing('/opt/wasi-sdk')
        if sdk and os.path.exists(os.path.join(sdk, 'bin', 'clang')):
            return (os.path.join(sdk, 'bin', 'clang'), os.path.join(sdk, 'share', 'wasi-sysroot'), None,
                    os.path.join(sdk, 'bin', 'wasm-ld'))
        llvm, lld = brew_prefix('llvm'), brew_prefix('lld')
        libc, rt = brew_prefix('wasi-libc'), brew_prefix('wasi-runtimes')
        if not (llvm and lld and libc and rt):
            raise TargetError("the wasm target needs a WebAssembly C toolchain: "
                              "`brew install llvm lld wasi-libc wasi-runtimes` (or set WASI_SDK_PATH to a wasi-sdk)")
        return (os.path.join(llvm, 'bin', 'clang'), os.path.join(libc, 'share', 'wasi-sysroot'),
                os.path.join(rt, 'share', 'wasi-runtimes'), os.path.join(lld, 'bin', 'wasm-ld'))

    def cc(self):
        clang, sysroot, resource, ld = self.toolchain()
        cmd = [clang, '--target=wasm32-wasip1', f'--sysroot={sysroot}', f'-fuse-ld={ld}']
        if resource:
            cmd += ['-resource-dir', resource]
        return cmd

    def cflags(self, kind):
        # Tern code runs on the wasm stack (no threads to give it a big one): make it 8MB
        flags = ['-Wl,-z,stack-size=8388608',
                 # the wasm cost model is conservative about unrolling; small fixed-length loops
                 # (n-body's 5 bodies) only get unrolled with a higher budget, as they do natively
                 '-mllvm', '-unroll-threshold=1000']
        if kind != 'exe':
            # a library for JavaScript: a reactor module; a runtime error in an exported call
            # unwinds with wasm exception handling (setjmp/longjmp), so the module keeps working
            flags += ['-mexec-model=reactor', '-DTERN_WASM_SJLJ', '-mllvm', '-wasm-enable-sjlj']
        return flags

    def libs(self, uses_sqlite, kind='exe'):
        return ['-lm'] + (['-lsetjmp'] if kind != 'exe' else [])

    def run(self, binary, args):
        wasmtime = shutil.which('wasmtime')
        if wasmtime:
            return subprocess.run([wasmtime, 'run', '--dir=.', '--dir=/tmp', '-S', 'inherit-env=y', binary] + args).returncode
        node = shutil.which('node')
        if not node:
            raise TargetError("running wasm needs Node.js 18+ or wasmtime")
        script = ("const {WASI}=require('node:wasi');const fs=require('fs');"
                  "const w=new WASI({version:'preview1',args:process.argv.slice(1),env:process.env,"
                  "preopens:{'.':'.','/tmp':'/tmp'},returnOnExit:true});"
                  "WebAssembly.instantiate(fs.readFileSync(process.argv[1]),{wasi_snapshot_preview1:w.wasiImport})"
                  ".then(({instance})=>{process.exitCode=w.start(instance);});")
        return subprocess.run([node, '--no-warnings', '-e', script, binary] + args).returncode


class Ios(Target):
    name = 'ios'
    portable = True
    sdk, triple = 'iphoneos', 'arm64-apple-ios15.0'

    def cc(self):
        if not shutil.which('xcrun'):
            raise TargetError("the iOS targets need Xcode (xcrun)")
        return ['xcrun', '--sdk', self.sdk, 'clang', '-target', self.triple]

    def cflags(self, kind):
        return []

    def libs(self, uses_sqlite, kind='exe'):
        return ['-lm'] + (['-lsqlite3'] if uses_sqlite else [])

    def shared_ext(self):
        return '.dylib'

    def run(self, binary, args):
        raise TargetError("programs built for an iPhone can't run here; use --target ios-sim, "
                          "or `ternc build --lib --target ios` and link the library into an Xcode app")


class IosSim(Ios):
    name = 'ios-sim'
    sdk, triple = 'iphonesimulator', 'arm64-apple-ios15.0-simulator'

    def run(self, binary, args):
        booted = subprocess.run(['xcrun', 'simctl', 'list', 'devices', 'booted'], capture_output=True, text=True).stdout
        if '(Booted)' not in booted:
            dev = os.environ.get('TERN_IOS_DEVICE') or self.pick_device()
            subprocess.run(['xcrun', 'simctl', 'boot', dev], capture_output=True)
            subprocess.run(['xcrun', 'simctl', 'bootstatus', dev], capture_output=True)
        env = dict(os.environ)
        for k in list(env):                    # simctl passes SIMCTL_CHILD_X to the program as X
            if k.startswith('TERN_') or k in ('DBPATH',):
                env['SIMCTL_CHILD_' + k] = env[k]
        return subprocess.run(['xcrun', 'simctl', 'spawn', 'booted', binary] + args, env=env).returncode

    def pick_device(self):
        out = subprocess.run(['xcrun', 'simctl', 'list', 'devices', 'available', '-j'], capture_output=True, text=True).stdout
        import json
        devs = [d for rt, ds in json.loads(out)['devices'].items() if 'iOS' in rt for d in ds]
        phones = [d for d in devs if 'iPhone' in d['name']] or devs
        if not phones:
            raise TargetError("no iOS simulator found (Xcode > Settings > Components)")
        return phones[-1]['udid']


class Android(Target):
    name = 'android'
    portable = True
    features = {'http', 'threads'}
    api = 24

    def ndk(self):
        ndk = os.environ.get('ANDROID_NDK_HOME') or os.environ.get('ANDROID_NDK_ROOT')
        if not ndk:
            sdk = os.environ.get('ANDROID_HOME') or os.path.expanduser('~/Library/Android/sdk')
            found = sorted(glob.glob(os.path.join(sdk, 'ndk', '*')))
            ndk = found[-1] if found else None
        if not ndk:
            raise TargetError("the android target needs the Android NDK (set ANDROID_NDK_HOME)")
        return ndk

    def cc(self):
        host = 'darwin-x86_64' if sys.platform == 'darwin' else 'linux-x86_64'
        clang = os.path.join(self.ndk(), 'toolchains', 'llvm', 'prebuilt', host, 'bin', 'clang')
        return [clang, f'--target=aarch64-linux-android{self.api}']

    def cflags(self, kind):
        return []

    def libs(self, uses_sqlite, kind='exe'):
        return ['-lm']

    def shared_ext(self):
        return '.so'

    def ar(self):
        host = 'darwin-x86_64' if sys.platform == 'darwin' else 'linux-x86_64'
        return [os.path.join(self.ndk(), 'toolchains', 'llvm', 'prebuilt', host, 'bin', 'llvm-ar')]

    def adb(self):
        sdk = os.environ.get('ANDROID_HOME') or os.path.expanduser('~/Library/Android/sdk')
        adb = shutil.which('adb') or first_existing(os.path.join(sdk, 'platform-tools', 'adb'))
        if not adb:
            raise TargetError("running on Android needs adb (Android SDK platform-tools)")
        return adb

    def run(self, binary, args):
        adb = self.adb()
        devices = subprocess.run([adb, 'devices'], capture_output=True, text=True).stdout.strip().splitlines()[1:]
        if not any(d.strip().endswith('device') for d in devices):
            raise TargetError("no Android device or emulator is connected "
                              "(start one, e.g. `emulator -avd Pixel_9a -no-window &`, then `adb wait-for-device`)")
        remote = f"/data/local/tmp/tern_{os.getpid()}_{os.path.basename(binary)}"
        if subprocess.run([adb, 'push', binary, remote], capture_output=True).returncode != 0:
            raise TargetError("adb push failed")
        env = ' '.join(f"{k}={v}" for k, v in os.environ.items() if k.startswith('TERN_') or k == 'DBPATH')
        q = ' '.join("'" + a.replace("'", "'\\''") + "'" for a in args)
        r = subprocess.run([adb, 'shell', f"cd /data/local/tmp && chmod 755 {remote} && {env} {remote} {q}; "
                                          f"echo \"__tern_rc=$?\" >&2; rm -f {remote}"],
                           capture_output=True, text=True)
        sys.stdout.write(r.stdout)
        rc = 1
        for line in r.stderr.splitlines():
            if line.startswith('__tern_rc='):
                rc = int(line.split('=')[1])
            else:
                sys.stderr.write(line + '\n')
        return rc


TARGETS = {'native': Target, 'wasm': Wasm, 'ios': Ios, 'ios-sim': IosSim,
           'android': Android, 'android-arm64': Android}


def get(name):
    if name not in TARGETS:
        raise TargetError(f"unknown target `{name}` (targets: {', '.join(TARGETS)})")
    return TARGETS[name]()
