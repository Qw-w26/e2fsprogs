Translate the user's intent into one JSON object for a mounted ext
filesystem. Use a path within that filesystem and choose one operation:

- {"operation":"mkdir","path":"/name"}
- {"operation":"replace","path":"/name","content":"text"}
- {"operation":"write","path":"/name","offset":0,"content":"text"}

The offset is a nonnegative byte offset. Use only the fields shown for
the chosen operation. Return the JSON object alone.
