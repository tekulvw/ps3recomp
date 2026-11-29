# Explicit single local HTTP route

Default behavior remains the existing HTTP transport. Capture-only exact1 keeps
priority and its existing stop85 before DNS/socket behavior. A distinct exact1
local-only switch permits one configured route, including repeated requests.
Unset/exact0 is legacy OFF. Every other explicit selection (including empty)
is malformed: raw logs stay suppressed and SendRequest stops85 before network.

The environment tuple specifies METHOD, HOST, PORT and PATH. Only GET over an
explicit http URI, with zero request bytes/content length, canonical dotted IPv4
in RFC1918 or127/8, decimal port1..65535 and an exact slash route without query,
fragment, whitespace/control characters is admitted. Missing/malformed tuple or
nonmatch stops85 before network using bounded redacted metadata. There is no URI
rewrite or fake response. The real request/Host/custom headers and response path
remain the transport's. Local-mode-only header validation rejects contradictory
Host/body framing, CRLF injection and request-buffer overflow before network. Numeric IPv4 resolution uses AI_NUMERICHOST; no redirect
following exists, and every later SendRequest is rechecked.

Local-mode logs contain bounded method/host/port/route and status/length only;
legacy raw URL/header logging is suppressed. Scheme/length/credential metadata
at transaction creation prevents accepting a truncated or incompatible URI.
No actual deployment endpoint or account data is part of this source change.


The console URI parser also rejects raw fragments in selected local mode before
normalization can discard them. It returns the normal invalid-URI error without
writing outputs or logging the raw URL. Default/explicit0 and capture1 preserve
legacy fragment parsing. An absent credential is NULL or a pointer to an empty
string (the latter is what console ParseUri emits); nonempty credentials reject.
Source qualification binds cellHttp.c, cellHttpUtil.c and the policy header.
