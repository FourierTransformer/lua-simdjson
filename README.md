# lua-simdjson
[![Build Status](https://github.com/FourierTransformer/lua-simdjson/actions/workflows/ci.yml/badge.svg?branch=master)](https://github.com/FourierTransformer/lua-simdjson/actions?query=branch%3Amaster)

A basic Lua binding to [simdjson](https://simdjson.org). The simdjson library is an incredibly fast JSON parser that uses SIMD instructions and fancy algorithms to parse JSON very quickly. It's been tested with LuaJIT 2.0/2.1 and Lua 5.1 to 5.5 on linux/osx/windows. It has a general parsing mode and a lazy mode that uses a JSON pointer.

Current simdjson version: 5.1.1

## Installation
If all the requirements are met, lua-simdjson can be install via luarocks with:

```
luarocks install lua-simdjson
```
Otherwise it can be installed manually by pulling the repo and running luarocks make.

## Requirements
 * lua-simdjson only works on 64bit systems.
 * a Lua build environment with support for C++17
   * g++ version 7+ and clang++ version 6+ or newer should work!

## Parsing
There are two main ways to parse JSON in lua-simdjson:
 1. With `parse`: this parses JSON and returns a Lua table with the parsed values
 2. With `open`: this reads in the JSON and keeps it in simdjson's internal format. The values can then be accessed using a JSON pointer (examples below)

Both of these methods also have support to read files on disc with `parseFile` and `openFile` respectively. If handling JSON from disk, these methods should be used and are incredibly fast.

## Typing
* lua-simdjson uses `simdjson.null` to represent `null` values from parsed JSON.
  * Any application should use that for comparison as needed.
* it uses `lua_pushnumber` and `lua_pushinteger` for JSON floats and ints respectively, so your Lua version may handle that slightly differently.
  * `lua_pushinteger` uses signed ints. A number from JSON larger than `LUA_MAXINTEGER` will be represented as a float/number
* All other types map as expected.

### Parse some JSON
The `parse` methods will return a normal Lua table that can be interacted with.
```lua
local simdjson = require("simdjson")
local response = simdjson.parse([[
{
    "Image": {
        "Width":  800,
        "Height": 600,
        "Title":  "View from 15th Floor",
        "Thumbnail": {
            "Url":    "http://www.example.com/image/481989943",
            "Height": 125,
            "Width":  100
        },
        "Animated" : false,
        "IDs": [116, 943, 234, 38793]
    }
}
]])
print(response["Image"]["Width"])

-- OR to parse a file from disk
local fileResponse = simdjson.parseFile("jsonexamples/twitter.json")
print(fileResponse["statuses"][1]["id"])

```

### Open some json
The `open` methods currently require the use of a JSON pointer, but are very quick. They are best used when you only need a part of a response. In the example below, it could be useful for just getting the `Thumnail` object with `:atPointer("/Image/Thumbnail")` which will then only create a Lua table with those specific values.
```lua
local simdjson = require("simdjson")
local response = simdjson.open([[
{
    "Image": {
        "Width":  800,
        "Height": 600,
        "Title":  "View from 15th Floor",
        "Thumbnail": {
            "Url":    "http://www.example.com/image/481989943",
            "Height": 125,
            "Width":  100
        },
        "Animated" : false,
        "IDs": [116, 943, 234, 38793]
    }
}
]])
print(response:atPointer("/Image/Width"))

-- OR to parse a file from disk
local fileResponse = simdjson.openFile("jsonexamples/twitter.json")
print(fileResponse:atPointer("/statuses/0/id")) --using a JSON pointer

```
Starting with version 0.2.0, the `atPointer` method is JSON pointer compliant.

The `open` and `parse` codeblocks should print out the same values. It's worth noting that the JSON pointer indexes from 0.

This lazy style of using the simdjson data structure could also be used with array access in the future.

### Decode Options
`parse` and `parseFile` accept an optional second table argument for per-call tuning (`maxDepth` and `bufferSize`), and `ParsedObject:atPointer` accepts an optional second table argument for `maxDepth`:

```lua
local simdjson = require("simdjson")

local data = simdjson.parse(json, {
    maxDepth = 64,
    bufferSize = 64 * 1024
})

local fileData = simdjson.parseFile("jsonexamples/twitter.json", {
    maxDepth = 64,
    bufferSize = 256 * 1024
})

local doc = simdjson.open(json)
local sub = doc:atPointer("/Image/Thumbnail", { maxDepth = 16 })
```

The default maximum depth and retained buffer size can also be configured globally per Lua VM:

```lua
simdjson.setMaxDecodeDepth(1024)        -- default: 1024 (range: 1..1024)
simdjson.setDecodeBufferSize(16 * 1024) -- default: 16 KiB (range: 1 B..64 MiB)

local maxDepth = simdjson.getMaxDecodeDepth()
local bufferSize = simdjson.getDecodeBufferSize()
```

- **`maxDepth`** caps the maximum nesting depth of JSON objects and arrays (default `1024`, maximum `1024`) to protect against deeply nested inputs.
- **`bufferSize`** sets the retained capacity limit for the per-VM reusable decode buffer and parser (default `16 KiB`, maximum `64 MiB`). Payloads larger than `bufferSize` still parse normally, and any oversized allocation is automatically shrunk back after the call finishes (whether it succeeds or errors). Increase `bufferSize` to minimise reallocations when repeatedly decoding large documents, or keep it lower to bound steady-state memory usage.

## Encoding
The `encode` method converts Lua values and tables into JSON strings. Its optional second argument is a table so that encoding options can be extended without changing the function signature.

```lua
local simdjson = require("simdjson")

local data = {
    name = "Alice",
    active = true,
    scores = {95, 87.5, 92}
}

local json = simdjson.encode(data)
local limited = simdjson.encode(data, {
    maxDepth = 10,
    bufferSize = 8192
})
```

The default maximum depth and initial buffer size can also be configured globally:

```lua
simdjson.setMaxEncodeDepth(128)
simdjson.setEncodeBufferSize(32 * 1024)

local maxDepth = simdjson.getMaxEncodeDepth()
local bufferSize = simdjson.getEncodeBufferSize()
```

Tables containing consecutive positive integer keys from 1 through n are encoded as arrays. Sparse and mixed-key tables are encoded as objects, which prevents small tables with very large indices from expanding into enormous arrays. `simdjson.null` represents JSON `null`. Numbers and booleans are formatted by simdjson's string builder, encoded strings are validated as UTF-8, non-finite numbers are rejected, and cyclic tables produce an error. `maxDepth` is limited to 128 to protect the native stack, and the initial `bufferSize` is capped at 64 MiB.

## Error Handling
lua-simdjson will error out with any errors from simdjson encountered while parsing. They are very good at helping identify what has gone wrong during parsing.

## Benchmarks
I ran some benchmarks against lua-cjson, rapidjson, and dkjson. For each test, I loaded the JSON into memory, and then had the parsers go through each file 100 times and took the average time it took to parse to a Lua table. You can see all the results in the [benchmark](benchmark/) folder. I've included a sample output run via Lua (the LuaJIT graph looks very similar, also in the benchmark folder). The y-axis is logarithmic, so every half step down is twice as fast.

![Lua Performance Column Chart](benchmark/lua-perf.png)

I also calculated the throughput for each of the files to show how it may affect real-world performance. You can also find a LuaJIT version in the benchmarks folder

![Lua Throughput Performance Chart](benchmark/lua-throughput.png)

All tested files are in the [jsonexamples folder](jsonexamples/).

lua-simdjson, like the simdjson library performs better on more modern hardware. These benchmarks were run on a ninth-gen i7 processor. On an older processor, rapidjson may perform better.

## Caveats & Alternatives
 * it only works on 64 bit systems
 * it builds a large binary. On a modern linux system, it ended up being \~200k (lua-cjson comes in at 42k)
 * since it's an external module, it's not quite as easy to just grab the file and go (dkjson has you covered here!)

## Philosophy
I plan to keep it fairly inline with what the original simdjson library is capable of doing, which really means not adding too many additional options.

## Licenses
 * The jsonexamples, src/simdjson.cpp, src/simdjson.h are unmodified from the released version simdjson under the Apache License 2.0.
 * All other files/folders are apart of lua-simdjson also under the Apache License 2.0.
