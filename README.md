# freeline

A quota gateway for free-tier APIs. Keeps your app under every provider's limit so you never hit a 429 HTTP error.


## Why a rate limiter for *free* APIs?

I think its simple, free tiers don't have one limit. They have four or five, stacked on top of each other, and most 429s come from the one you weren't thinking about. (429 error is an HTTP error code which means you are sending too many requests to you API.)

A typical free provider is actually this:
1. **RPM** - requests per minute
2. **RPD** - requests per day
3. **TPM** - tokens per minute (LLM providers)
4. **Monthly token cap** - per calendar month, no daily reset
5. **Concurrent requests** - some cap how many you can have in flight at once

Your code is usually watching one of these. Maybe two. The rest kill you silently.

The script that pushed me into writing this was simple. Groq free tier, one key,a small agent making chat calls in a loop with a `time.sleep(2)` between them to "stay under RPM". It ran fine for an hour, then it started giving me 429 errors. I was under RPM the whole time. What I'd blown through was the daily request cap, which I hadn't even known existed until I read the error page.

Two more things make this annoying enough to be worth a tool:

1. **Every provider shapes limits differently.** Groq, Gemini, OpenRouter, HF
   Inference, Mistral - all of them publish different numbers in different
   places, and some change the limits silently. Your retry wrapper ends up with
   per-provider special-casing.

2. **Most people building side projects have multiple free keys.** A personal
   Gmail account for one, a college email for another, a throwaway for a third.
   There's no clean way to spread load across them, you end up hardcoding
   `KEY_1, KEY_2, KEY_3` and a modulo counter, which breaks the moment one key
   gets consumed faster than the others.

### What about LiteLLM / Portkey / Helicone?

They exist and they're good at what they do, but they're built around the assumption that you're paying. LiteLLM will *route* your request across providers; it won't stop you from making one when you've got two calls left in your daily quota. Helicone shows you observability after the fact. None of them have "refuse by default when free is exhausted" as a design goal, because their paying customers would hate that.

`freeline` has exactly that as its design goal.

### What `freeline` does

1. Tracks all five limit windows per provider, per key, locally
2. Pre-flight check before every request: "do I have budget in all windows?"
3. If not, picks another key for the same provider, or another provider in the same equivalence class (chat-fast, embed, stt).
4. If nothing has budget: queues, waits, or refuses loudly, never silently 429s.
5. Persists state to a single mmap'd file so it survives restarts.
6. Updates its model from real 429 responses, so even a stale registry self-corrects.

### What it doesn't do

1. Route to paid tiers. There aren't any. That's the whole point.
2. Fancy web dashboard. `freeline status` and `freeline status --json` cover it.
3. Replace observability tools. If you want traces and spans, use Helicone alongside this.

---

## How it's built

Two pieces:

1. **C core** (`core/`): its the quota engine. Token buckets for rate windows, calendar-aligned resets for daily/monthly caps, mmap persistence, `flock()` for cross-process safety. No allocations in the hot path.
2. **Python wrapper** (`python/`) — CLI, OpenAI-compatible proxy, provider adapters, registry loader. Calls into the C core via `ctypes`.

The split isn't gratuitous or thankful, the quota engine runs on every request and needs to be fast, allocation-free, and easy to persist. Everything else iterates faster in Python.

## Install & run

Requires Python 3.10+ and a C compiler. Works on Linux, macOS, WSL, and Windows native.

### Linux / macOS / WSL

```sh
# Build the C core
cd core && make && cd ..

# Install the Python side
pip install -e ./python

# Set at least one provider key in your env
export GROQ_API_KEY=gsk_...
# optional:
export GEMINI_API_KEY=...
export OPENROUTER_API_KEY=...

# See what's registered
freeline providers

# Start the proxy
freeline proxy
# freeline proxy listening on http://127.0.0.1:8080
```

### Windows (native, no WSL)

Needs Visual Studio Build Tools 2022 (free) with the "Desktop development with C++" workload for `cl.exe` and `nmake`.

```cmd
REM Open the "Developer Command Prompt for VS 2022" (or run vcvars64.bat first)
cd D:\freeline\core
nmake /f nmake.mak

REM Install the Python side (any shell works)
pip install -e D:\freeline\python

REM Set at least one provider key
set GROQ_API_KEY=gsk_...

freeline providers
freeline proxy
```

Then point any OpenAI-SDK client at freeline instead of OpenAI:

```sh
export OPENAI_BASE_URL=http://127.0.0.1:8080/v1
export OPENAI_API_KEY=anything   # freeline uses its own registered keys
```

Your existing agent code is unchanged. Watch quota live from another terminal:

```sh
freeline tail                    # live table
freeline status --json | jq      # machine-readable
```

## Reading `freeline status`

Each row in the status table is one API key under one provider. Here's what each column means:

1. **provider** - the upstream service (`groq`, `gemini-free`, and so on).
2. **key** - label for that service's API key. One provider can have several, each tracked separately.
3. **class** - equivalence class for routing. Keys in the same class are interchangeable, so freeline can fall over to another one when a key runs out.
4. **inflt** - requests currently in flight against this key (not yet replied to).
5. **RPM** - requests remaining this minute. Shown as `tokens/cap`.
6. **RPD** - requests remaining today. Resets at UTC midnight.
7. **TPM** - tokens (not requests) remaining this minute. LLM providers count both.
8. **MONTH** - tokens remaining this calendar month. Resets on UTC 1st. `-` if the provider doesn't have a monthly cap.
9. **reqs** - lifetime count of requests freeline sent through this key.
10. **429s** - lifetime count of upstream rate-limit rejections observed.

RPM and TPM are rate windows, they refill continuously as time passes. RPD and MONTH are quota windows, they stay at their current value until the calendar flips, then snap back to cap.

Cells go red when a window is 80% used or more. The whole row goes red when the key is in exponential-backoff after too many 429s from the upstream.

## Routing

Set the OpenAI `model` field to control which provider freeline picks:

1. `"model": "class:1"` - pick any provider in equivalence class 1 (chat-fast) that has budget. Falls over automatically.
- `"model": "groq"` - pin to a specific provider.
2. Omit -> defaults to `class:1`.

The real model name goes to the upstream provider as-is; name your equivalence classes in `providers/registry.yaml` to match how you think about them.


