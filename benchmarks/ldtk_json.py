import os
os.chdir('benchmarks')


_2489KB = 'WorldMap_GridVania_layout.ldtk'
_1093KB = 'WorldMap_Free_layout.ldtk'
_339KB = 'Typical_2D_platformer_example.ldtk'

with open(f'res/{_2489KB}', 'r') as f:
    json_content = f.read()

data: dict = JSON.parse(json_content)
assert isinstance(data, dict)

# serialize and deserialize
dumped: str = JSON.stringify(data)
loaded: dict = JSON.parse(dumped)
assert len(data) == len(loaded)
assert data == loaded
