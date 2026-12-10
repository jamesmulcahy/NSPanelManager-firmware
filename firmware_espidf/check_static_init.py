# Fail the build if a `static inline` data member (or other inline variable) needs dynamic initialisation.
#
# Such a variable is initialised by the static constructor of every file that includes its header, behind a guard
# variable: a `static inline std::string` in a header included by 35 files is 35 copies of its constructor call.
# In 259482c that was 46.5 KB of the nearly full OTA partition, for 154 variables. Declare the member `static`
# in the header and define it in the .cpp instead. Members that are constant-initialised and trivially
# destructible (ints, bools, enums, pointers, std::atomic of those, constexpr) cost nothing and may stay inline.
#
# The check reads the linked ELF: only inline variables and function-local statics get a guard variable, so a
# guard for anything that is not function-local is exactly the pattern above, whatever its type.
import subprocess

Import("env")

# Demangled names (as in "guard variable for <name>", without [abi:cxx11]) that may stay inline.
ALLOWED = set()


def _check(target, source, env):
    elf = str(target[0])
    nm = env.subst("$CC").replace("gcc", "nm")
    out = subprocess.run([nm, "-C", elf], env=env["ENV"], capture_output=True, text=True, check=True).stdout
    offenders = []
    for line in out.splitlines():
        _, _, name = line.partition(" guard variable for ")
        if not name:
            continue
        name = name.replace("[abi:cxx11]", "")
        if "(" in name or name in ALLOWED:  # Function-local statics are guarded once, where they are used
            continue
        offenders.append(name)
    if offenders:
        print("\n".join(["Error: inline variables with dynamic initialisation (define them in the .cpp; see %s):"
                         % "check_static_init.py"] + sorted(set(offenders))))
        return 1
    return 0


env.AddPostAction("$BUILD_DIR/${PROGNAME}.elf", _check)
