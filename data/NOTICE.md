# state_map.json

`state_map.json` maps every Bedrock 1.26.60 block state to the Java Edition block state it corresponds to. It is
generated with the block mappings of [Chunker](https://github.com/HiveGamesOSS/Chunker) by
`tools/statemap/GenerateStateMap.java` (see the comment at the top of that file to regenerate it).

- Chunker commit: `e11d653773c206d8fc524856b8606d3cf0291540` (2026-11-19)
- Bedrock block states: `cli/data/bedrock/1.26.60.0/block_states.json` from that commit
- Java target: 26.4 (same block names as 1.21.11 for every block both versions have)
- 23,553 of 23,960 Bedrock states are mapped. The rest are Education Edition blocks and blocks that are entities in
  Java Edition (item frames).

Chunker is licensed under the MIT License:

```text
MIT License

Copyright (c) 2024 Hive Games

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```
