import os
import re
# the pristine source: the owner's local checkout if present, else the copy setup.sh just staged (third_party/lsfg-vk)
src = os.path.expanduser("~/build-328/ps5/coreorbis/orbis-shims/lsfg/lsfg_backend.cpp")
if not os.path.exists(src):
    src = "/tmp/lsfg-src/lsfg_backend.cpp"
text = open(src).read()

# declare the marker at the top of the Create function's namespace (after #include block)
decl = 'extern "C" void lsfg_mark(int n);\n'
text = text.replace('#include "lsfg_translate.h"\n', '#include "lsfg_translate.h"\n' + decl)

# insert markers at key points inside Create()
# after the storage/sampled checks loop, before the wide_flow logic
text = text.replace(
    "\tconst bool r8_ok = storage(LSFG_FLOW_FORMAT);",
    "\tlsfg_mark(21);\n\tconst bool r8_ok = storage(LSFG_FLOW_FORMAT);"
)
# after the border sampler loop, before LsfgShaders
text = text.replace(
    "\tm_shaders = std::make_unique<LsfgShaders>",
    "\tlsfg_mark(22);\n\tm_shaders = std::make_unique<LsfgShaders>"
)
# after LsfgShaders, before LsfgChain
text = text.replace(
    "\tm_chain = std::make_unique<LsfgChain>",
    "\tlsfg_mark(23);\n\tm_chain = std::make_unique<LsfgChain>"
)
# after LsfgChain, before LsfgImage
text = text.replace(
    "\tm_output = std::make_unique<LsfgImage>",
    "\tlsfg_mark(24);\n\tm_output = std::make_unique<LsfgImage>"
)
# after m_output / SetTarget, before the final success
text = text.replace(
    "\tm_width = width;",
    "\tlsfg_mark(25);\n\tm_width = width;"
)

open("/tmp/lsfg-src/lsfg_backend.cpp", "w").write(text)
print("wrote /tmp/lsfg-src/lsfg_backend.cpp with markers 21..25")
