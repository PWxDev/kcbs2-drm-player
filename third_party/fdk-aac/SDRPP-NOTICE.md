# FDK AAC source notice

This source tree is Fraunhofer FDK AAC 2.0.3, pinned from upstream commit
`2212850` of `https://github.com/mstorsjo/fdk-aac`.

It is built as a static dependency of the FM-CDR decoder to access the MPEG-4
SBR parser and synthesis implementation. The upstream license is included in
`NOTICE` and applies to this source tree. FDK AAC's license does not grant any
patent licenses; downstream distributors should review the upstream notice and
applicable patent terms.

Third-party modifications by SDR++ (2026-10-01):
`libSBRdec/include/sbrdecoder.h` and `libSBRdec/src/sbrdecoder.cpp` add an
optional `allowDraZeroPadding` argument to `sbrDecoder_Parse`. DRA auxiliary
blocks can include whole zero padding bytes after the SBR syntax. When opted
in, the parser accepts those bytes only after checking that every remaining
bit is zero. Existing AAC callers retain the original padding limit because
the argument defaults to zero. The modified files carry change notices and
identify the library as a Third-Party Modified Version.
