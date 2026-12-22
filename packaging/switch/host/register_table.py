"""Express the generated SetFunction sequence as a loop for the Linux host test."""
import re
import sys
from pathlib import Path

source, dest = map(Path, sys.argv[1:])
header, body = source.read_text().split('IModuleRegistrar* registrar) {')
calls = [line.strip() for line in body.strip().removesuffix('}').splitlines() if line.strip()]
rows = []
for call in calls:
    match = re.fullmatch(r'registrar->SetFunction\((0x[0-9a-fA-F]+), (\w+)\);', call)
    if not match:
        raise ValueError(call)
    rows.append(f'    {{{match[1]}, {match[2]}}},\n')
if not rows:
    raise ValueError('No TU3 functions')
dest.write_text(header + '''IModuleRegistrar* registrar) {
  static const struct { uint32_t address; PPCFunc* fn; } table[] = {
''' + ''.join(rows) + '''  };
  for (const auto& entry : table) registrar->SetFunction(entry.address, entry.fn);
}
''')
print(f'Preserved {len(rows)} guest registrations')
