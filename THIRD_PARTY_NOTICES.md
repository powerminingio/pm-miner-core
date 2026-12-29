# Third-party notices: pm-miner-core

Firmware built from pm-miner-core contains the third-party software listed here. Each entry names the
copyright holders and the licence, and gives either the licence text (in this file) or the exact place
where the full text is published. Section 6 names the projects this firmware learned from.

| Component | Version | Licence | Section |
|---|---|---|---|
| libsecp256k1 (bitcoin-core) | 0.6.0 | MIT | 1.1 |
| mDNS (Espressif esp-protocols), modified | 1.15.1 | Apache-2.0 | 1.2 |
| cJSON | 1.7.19 | MIT | 2.1 |
| ESP-IDF, with Espressif's prebuilt Wi-Fi, PHY, coexistence and Bluetooth controller libraries | 6.1 | Apache-2.0 | 3.1 |
| FreeRTOS kernel | 10.5.1 | MIT (Espressif changes Apache-2.0) | 3.2 |
| lwIP | 2.2.0 | BSD-3-Clause | 3.3 |
| Mbed TLS and TF-PSA-Crypto | 4.1.0 and 1.1.0 | Apache-2.0 | 3.4 |
| Apache Mynewt NimBLE | 1.6.0 | Apache-2.0 | 3.5 |
| TinyCrypt, including micro-ecc | ESP-IDF 6.1 copy | BSD-3-Clause and BSD-2-Clause | 3.6 |
| wpa_supplicant | 2.10 | BSD-3-Clause | 3.7 |
| HTTP Parser | 2.7.0 | MIT | 3.8 |
| TLSF memory allocator | 3.1 | BSD-3-Clause | 3.9 |
| Xtensa HAL (Cadence) | ESP-IDF 6.1 copy | MIT | 3.10 |
| picolibc | 1.8.10 | BSD-family (newlib licences) | 3.11 |
| GCC runtime libraries (libgcc, libstdc++) | ESP-IDF 6.1 toolchain | GPL-3.0 with the GCC Runtime Library Exception 3.1 | 3.12 |

---

## 1. Components vendored in this repository

### 1.1 libsecp256k1

`components/vendor/secp256k1`: bitcoin-core/secp256k1 v0.6.0 (https://github.com/bitcoin-core/secp256k1),
unmodified, trimmed to the ElligatorSwift, extrakeys and Schnorr signature modules the Stratum V2
handshake needs. Licence: `COPYING` in that directory.

```text
Copyright (c) 2013 Pieter Wuille

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
```

### 1.2 mDNS

`components/vendor/mdns`: Espressif's `espressif/mdns` 1.15.1 from the esp-protocols repository
(https://github.com/espressif/esp-protocols/tree/master/components/mdns), Copyright Espressif
Systems (Shanghai) CO LTD. Licensed under the Apache License, Version 2.0 (full text: section 4, and
`components/vendor/mdns/LICENSE`).

Modified by PowerMining.io: the probe conflict tie-break (`resolve_probe_tiebreak()` in
`private_include/mdns_probe_tiebreak.h`, called from `mdns_receive.c`) follows RFC 6762 sections 8.1
and 8.2. The modified file's header records the change, and `components/vendor/mdns/VENDORED.md`
describes it.

## 2. Components from the ESP Component Registry

### 2.1 cJSON

`espressif/cjson` 1.7.19~2 (`dependencies.lock`), which packages cJSON 1.7.19
(https://github.com/DaveGamble/cJSON).

```text
Copyright (c) 2009-2017 Dave Gamble and cJSON contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
```

## 3. ESP-IDF and the components it links in

Every image is built with ESP-IDF v6.1 (https://github.com/espressif/esp-idf). The components below
are the ones whose code the linker puts into the application or the bootloader (section 5 says how
to check that). Paths are relative to the ESP-IDF v6.1 tree.

### 3.1 ESP-IDF

Copyright 2015-2026 Espressif Systems (Shanghai) CO LTD. Licensed under the Apache License,
Version 2.0 (full text: section 4; `LICENSE` in the ESP-IDF tree).

This covers ESP-IDF's own components (drivers, HAL, Wi-Fi and network glue, HTTP server and
client, ESP-TLS, NVS, partition and OTA support, the bootloader, the C++ runtime support) and
Espressif's prebuilt binary libraries, each published under the Apache License, Version 2.0:

- Wi-Fi: `components/esp_wifi/lib` (https://github.com/espressif/esp32-wifi-lib), `LICENSE` there;
- PHY: `components/esp_phy/lib` (https://github.com/espressif/esp-phy-lib), `LICENSE` there;
- coexistence: `components/esp_coex/lib` (https://github.com/espressif/esp-coex-lib), `LICENSE` there;
- Bluetooth controller: `components/bt/controller/lib_esp32c3_family`
  (https://github.com/espressif/esp32c3-bt-lib), `LICENSE` there.

**These four libraries are binaries without source code.** ESP-IDF downloads them from Espressif when the
firmware is built. They are not in the pm-miner-core repository and not part of that project or its
GPL-3.0 licence. Anyone who passes on a built image must check the licence terms themselves.

### 3.2 FreeRTOS kernel

FreeRTOS kernel 10.5.1 (https://github.com/FreeRTOS/FreeRTOS-Kernel), Copyright (C) 2021
Amazon.com, Inc. or its affiliates, with Espressif's changes (Apache-2.0, section 4).
`components/freertos/FreeRTOS-Kernel/LICENSE.md`:

```text
Copyright (C) 2021 Amazon.com, Inc. or its affiliates.  All Rights Reserved.

MIT License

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

### 3.3 lwIP

lwIP 2.2.0 (https://savannah.nongnu.org/projects/lwip/), with Espressif's changes.
`components/lwip/lwip/COPYING`:

```text
Copyright (c) 2001, 2002 Swedish Institute of Computer Science.
All rights reserved.

Redistribution and use in source and binary forms, with or without modification,
are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice,
   this list of conditions and the following disclaimer.
2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.
3. The name of the author may not be used to endorse or promote products
   derived from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR IMPLIED
WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT
SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT
OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING
IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY
OF SUCH DAMAGE.
```

### 3.4 Mbed TLS and TF-PSA-Crypto

Mbed TLS 4.1.0 (https://github.com/Mbed-TLS/mbedtls) and TF-PSA-Crypto 1.1.0
(https://github.com/Mbed-TLS/TF-PSA-Crypto), Copyright The Mbed TLS Contributors, with Espressif's
changes. Both are offered under Apache-2.0 OR GPL-2.0-or-later; this product uses them under the
Apache License, Version 2.0 (full text: section 4; `components/mbedtls/mbedtls/LICENSE`).

### 3.5 Apache Mynewt NimBLE

NimBLE 1.6.0 (https://github.com/apache/mynewt-nimble), the Bluetooth LE host used by the setup
service. Licensed under the Apache License, Version 2.0 (full text: section 4;
`components/bt/host/nimble/nimble/LICENSE`). Its `NOTICE` file:

```text
Apache Mynewt NimBLE
Copyright 2015-2022 The Apache Software Foundation
Modifications Copyright 2017-2022 Espressif Systems (Shanghai) CO., LTD.

This product includes software developed at
The Apache Software Foundation (http://www.apache.org/).

Portions of this software were developed at
Runtime Inc, copyright 2015.
```

### 3.6 TinyCrypt

The AES, CMAC and ECC routines NimBLE uses for pairing, `components/bt/common/tinycrypt`.
`components/bt/common/tinycrypt/LICENSE`:

```text
================================================================================

                     TinyCrypt Cryptographic Library

================================================================================

          Copyright (c) 2017, Intel Corporation. All rights reserved.

Redistribution and use in source and binary forms, with or without modification,
are permitted provided that the following conditions are met:

  - Redistributions of source code must retain the above copyright notice, this
      list of conditions and the following disclaimer.

  - Redistributions in binary form must reproduce the above copyright notice,
      this list of conditions and the following disclaimer in the documentation
      and/or other materials provided with the distribution.

  - Neither the name of the Intel Corporation nor the names of its contributors
      may be used to endorse or promote products derived from this software
      without specific prior written permission.


THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR
ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON
ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

================================================================================
Copyright (c) 2014, Kenneth MacKay
All rights reserved.

https://github.com/kmackay/micro-ecc

Redistribution and use in source and binary forms, with or without modification,
are permitted provided that the following conditions are met:
 * Redistributions of source code must retain the above copyright notice, this
   list of conditions and the following disclaimer.
 * Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR
ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON
ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

================================================================================
```

### 3.7 wpa_supplicant

wpa_supplicant 2.10 (https://w1.fi/wpa_supplicant/), Espressif's fork in
`components/wpa_supplicant`. `COPYING` and the licence section of `README` there:

```text
wpa_supplicant and hostapd
--------------------------

Copyright (c) 2002-2022, Jouni Malinen <j@w1.fi> and contributors
All Rights Reserved.

This software may be distributed, used, and modified under the terms of
BSD license:

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are
met:

1. Redistributions of source code must retain the above copyright
   notice, this list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright
   notice, this list of conditions and the following disclaimer in the
   documentation and/or other materials provided with the distribution.

3. Neither the name(s) of the above-listed copyright holder(s) nor the
   names of its contributors may be used to endorse or promote products
   derived from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
"AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

### 3.8 HTTP Parser

HTTP Parser 2.7.0 (https://github.com/nodejs/http-parser), used by the HTTP server and client.
`components/http_parser/LICENSE.txt`:

```text
Based on src/http/ngx_http_parse.c from NGINX copyright Igor Sysoev

Additional changes are licensed under the same terms as NGINX and
copyright Joyent, Inc. and other Node contributors. All rights reserved.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to
deal in the Software without restriction, including without limitation the
rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
sell copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
IN THE SOFTWARE.
```

### 3.9 TLSF memory allocator

TLSF 3.1 (https://github.com/espressif/tlsf, a fork of https://github.com/mattconte/tlsf),
`components/heap/tlsf`, SPDX `BSD-3-Clause`:

```text
Copyright (c) 2006-2016, Matthew Conte
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:
    * Redistributions of source code must retain the above copyright
      notice, this list of conditions and the following disclaimer.
    * Redistributions in binary form must reproduce the above copyright
      notice, this list of conditions and the following disclaimer in the
      documentation and/or other materials provided with the distribution.
    * Neither the name of the copyright holder nor the
      names of its contributors may be used to endorse or promote products
      derived from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL MATTHEW CONTE BE LIABLE FOR ANY
DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

### 3.10 Xtensa HAL

The Xtensa core HAL library `components/xtensa/esp32s3/libxt_hal.a` and its headers.
From `components/xtensa/include/xtensa/hal.h`:

```text
Copyright (c) 1999-2015 Cadence Design Systems, Inc.

Permission is hereby granted, free of charge, to any person obtaining
a copy of this software and associated documentation files (the
"Software"), to deal in the Software without restriction, including
without limitation the rights to use, copy, modify, merge, publish,
distribute, sublicense, and/or sell copies of the Software, and to
permit persons to whom the Software is furnished to do so, subject to
the following conditions:

The above copyright notice and this permission notice shall be included
in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
```

### 3.11 picolibc

The C library (`CONFIG_LIBC_PICOLIBC`): picolibc 1.8.10 (https://github.com/picolibc/picolibc),
Copyright Keith Packard, The Newlib Project and others, under BSD-family licences (mainly BSD-3-Clause
and BSD-2-Clause, plus the newlib permissive licences). The full text, about 6,300 lines with one
entry per file group, is `COPYING.picolibc` at https://github.com/picolibc/picolibc/blob/main/COPYING.picolibc,
also shipped with ESP-IDF v6.1 as `components/esp_libc/COPYING.picolibc`.

### 3.12 GCC runtime libraries

`libgcc` and `libstdc++` from the ESP-IDF v6.1 toolchain (Espressif's build of GCC,
https://github.com/espressif/crosstool-NG), Copyright Free Software Foundation, Inc. They are
GPL-3.0 with the GCC Runtime Library Exception, version 3.1
(https://www.gnu.org/licenses/gcc-exception-3.1.html), which lets a program compiled with GCC
carry them under its own terms. Listed for completeness; the exception sets no notice condition.

---

## 4. Apache License, Version 2.0

The text that applies to every component above licensed under Apache-2.0
(also `components/vendor/mdns/LICENSE` here and `LICENSE` in ESP-IDF).

```text
                                 Apache License
                           Version 2.0, January 2004
                        http://www.apache.org/licenses/

   TERMS AND CONDITIONS FOR USE, REPRODUCTION, AND DISTRIBUTION

   1. Definitions.

      "License" shall mean the terms and conditions for use, reproduction,
      and distribution as defined by Sections 1 through 9 of this document.

      "Licensor" shall mean the copyright owner or entity authorized by
      the copyright owner that is granting the License.

      "Legal Entity" shall mean the union of the acting entity and all
      other entities that control, are controlled by, or are under common
      control with that entity. For the purposes of this definition,
      "control" means (i) the power, direct or indirect, to cause the
      direction or management of such entity, whether by contract or
      otherwise, or (ii) ownership of fifty percent (50%) or more of the
      outstanding shares, or (iii) beneficial ownership of such entity.

      "You" (or "Your") shall mean an individual or Legal Entity
      exercising permissions granted by this License.

      "Source" form shall mean the preferred form for making modifications,
      including but not limited to software source code, documentation
      source, and configuration files.

      "Object" form shall mean any form resulting from mechanical
      transformation or translation of a Source form, including but
      not limited to compiled object code, generated documentation,
      and conversions to other media types.

      "Work" shall mean the work of authorship, whether in Source or
      Object form, made available under the License, as indicated by a
      copyright notice that is included in or attached to the work
      (an example is provided in the Appendix below).

      "Derivative Works" shall mean any work, whether in Source or Object
      form, that is based on (or derived from) the Work and for which the
      editorial revisions, annotations, elaborations, or other modifications
      represent, as a whole, an original work of authorship. For the purposes
      of this License, Derivative Works shall not include works that remain
      separable from, or merely link (or bind by name) to the interfaces of,
      the Work and Derivative Works thereof.

      "Contribution" shall mean any work of authorship, including
      the original version of the Work and any modifications or additions
      to that Work or Derivative Works thereof, that is intentionally
      submitted to Licensor for inclusion in the Work by the copyright owner
      or by an individual or Legal Entity authorized to submit on behalf of
      the copyright owner. For the purposes of this definition, "submitted"
      means any form of electronic, verbal, or written communication sent
      to the Licensor or its representatives, including but not limited to
      communication on electronic mailing lists, source code control systems,
      and issue tracking systems that are managed by, or on behalf of, the
      Licensor for the purpose of discussing and improving the Work, but
      excluding communication that is conspicuously marked or otherwise
      designated in writing by the copyright owner as "Not a Contribution."

      "Contributor" shall mean Licensor and any individual or Legal Entity
      on behalf of whom a Contribution has been received by Licensor and
      subsequently incorporated within the Work.

   2. Grant of Copyright License. Subject to the terms and conditions of
      this License, each Contributor hereby grants to You a perpetual,
      worldwide, non-exclusive, no-charge, royalty-free, irrevocable
      copyright license to reproduce, prepare Derivative Works of,
      publicly display, publicly perform, sublicense, and distribute the
      Work and such Derivative Works in Source or Object form.

   3. Grant of Patent License. Subject to the terms and conditions of
      this License, each Contributor hereby grants to You a perpetual,
      worldwide, non-exclusive, no-charge, royalty-free, irrevocable
      (except as stated in this section) patent license to make, have made,
      use, offer to sell, sell, import, and otherwise transfer the Work,
      where such license applies only to those patent claims licensable
      by such Contributor that are necessarily infringed by their
      Contribution(s) alone or by combination of their Contribution(s)
      with the Work to which such Contribution(s) was submitted. If You
      institute patent litigation against any entity (including a
      cross-claim or counterclaim in a lawsuit) alleging that the Work
      or a Contribution incorporated within the Work constitutes direct
      or contributory patent infringement, then any patent licenses
      granted to You under this License for that Work shall terminate
      as of the date such litigation is filed.

   4. Redistribution. You may reproduce and distribute copies of the
      Work or Derivative Works thereof in any medium, with or without
      modifications, and in Source or Object form, provided that You
      meet the following conditions:

      (a) You must give any other recipients of the Work or
          Derivative Works a copy of this License; and

      (b) You must cause any modified files to carry prominent notices
          stating that You changed the files; and

      (c) You must retain, in the Source form of any Derivative Works
          that You distribute, all copyright, patent, trademark, and
          attribution notices from the Source form of the Work,
          excluding those notices that do not pertain to any part of
          the Derivative Works; and

      (d) If the Work includes a "NOTICE" text file as part of its
          distribution, then any Derivative Works that You distribute must
          include a readable copy of the attribution notices contained
          within such NOTICE file, excluding those notices that do not
          pertain to any part of the Derivative Works, in at least one
          of the following places: within a NOTICE text file distributed
          as part of the Derivative Works; within the Source form or
          documentation, if provided along with the Derivative Works; or,
          within a display generated by the Derivative Works, if and
          wherever such third-party notices normally appear. The contents
          of the NOTICE file are for informational purposes only and
          do not modify the License. You may add Your own attribution
          notices within Derivative Works that You distribute, alongside
          or as an addendum to the NOTICE text from the Work, provided
          that such additional attribution notices cannot be construed
          as modifying the License.

      You may add Your own copyright statement to Your modifications and
      may provide additional or different license terms and conditions
      for use, reproduction, or distribution of Your modifications, or
      for any such Derivative Works as a whole, provided Your use,
      reproduction, and distribution of the Work otherwise complies with
      the conditions stated in this License.

   5. Submission of Contributions. Unless You explicitly state otherwise,
      any Contribution intentionally submitted for inclusion in the Work
      by You to the Licensor shall be under the terms and conditions of
      this License, without any additional terms or conditions.
      Notwithstanding the above, nothing herein shall supersede or modify
      the terms of any separate license agreement you may have executed
      with Licensor regarding such Contributions.

   6. Trademarks. This License does not grant permission to use the trade
      names, trademarks, service marks, or product names of the Licensor,
      except as required for reasonable and customary use in describing the
      origin of the Work and reproducing the content of the NOTICE file.

   7. Disclaimer of Warranty. Unless required by applicable law or
      agreed to in writing, Licensor provides the Work (and each
      Contributor provides its Contributions) on an "AS IS" BASIS,
      WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or
      implied, including, without limitation, any warranties or conditions
      of TITLE, NON-INFRINGEMENT, MERCHANTABILITY, or FITNESS FOR A
      PARTICULAR PURPOSE. You are solely responsible for determining the
      appropriateness of using or redistributing the Work and assume any
      risks associated with Your exercise of permissions under this License.

   8. Limitation of Liability. In no event and under no legal theory,
      whether in tort (including negligence), contract, or otherwise,
      unless required by applicable law (such as deliberate and grossly
      negligent acts) or agreed to in writing, shall any Contributor be
      liable to You for damages, including any direct, indirect, special,
      incidental, or consequential damages of any character arising as a
      result of this License or out of the use or inability to use the
      Work (including but not limited to damages for loss of goodwill,
      work stoppage, computer failure or malfunction, or any and all
      other commercial damages or losses), even if such Contributor
      has been advised of the possibility of such damages.

   9. Accepting Warranty or Additional Liability. While redistributing
      the Work or Derivative Works thereof, You may choose to offer,
      and charge a fee for, acceptance of support, warranty, indemnity,
      or other liability obligations and/or rights consistent with this
      License. However, in accepting such obligations, You may act only
      on Your own behalf and on Your sole responsibility, not on behalf
      of any other Contributor, and only if You agree to indemnify,
      defend, and hold each Contributor harmless for any liability
      incurred by, or claims asserted against, such Contributor by reason
      of your accepting any such warranty or additional liability.

   END OF TERMS AND CONDITIONS

   APPENDIX: How to apply the Apache License to your work.

      To apply the Apache License to your work, attach the following
      boilerplate notice, with the fields enclosed by brackets "[]"
      replaced with your own identifying information. (Don't include
      the brackets!)  The text should be enclosed in the appropriate
      comment syntax for the file format. We also recommend that a
      file or class name and description of purpose be included on the
      same "printed page" as the copyright notice for easier
      identification within third-party archives.

   Copyright [yyyy] [name of copyright owner]

   Licensed under the Apache License, Version 2.0 (the "License");
   you may not use this file except in compliance with the License.
   You may obtain a copy of the License at

       http://www.apache.org/licenses/LICENSE-2.0

   Unless required by applicable law or agreed to in writing, software
   distributed under the License is distributed on an "AS IS" BASIS,
   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
   See the License for the specific language governing permissions and
   limitations under the License.
```

---

## 5. Keeping this file current

- What the firmware links is in the linker map, `build_<board>/pm-miner.map` (and
  `build_<board>/bootloader/bootloader.map`): the archives in its memory map section. Every board links the
  same third-party set.
- A new vendored directory (`components/vendor/`), managed component (`managed_components/`,
  `dependencies.lock`) or imported source file needs an entry here. `ThirdPartyNoticesTests` in
  `test/test_system_integration.py` fails when one is missing.

---

## 6. Projects used as references

pm-miner-core is inspired by ESP-Miner (https://github.com/bitaxeorg/ESP-Miner), the firmware of the Bitaxe.
One part of this firmware is based on its code (6.1). The other projects below helped us understand how the
hardware and the protocols behave. We thank their authors.

### 6.1 Bluetooth setup service

The Bluetooth LE setup service (`components/bluetooth`) uses the setup protocol created by WantClue
(https://github.com/WantClue) and adopted by ESP-Miner, the Bitaxe firmware, in pull request #1827
(https://github.com/bitaxeorg/ESP-Miner/pull/1827, merged 6 August 2026). It keeps that protocol's
identifiers, field limits, commands and status messages, so that setup apps written for ESP-Miner
devices also work with this one. We thank WantClue for creating and publishing it.

The service in this firmware is based on ESP-Miner's `main/setup_ble.c` by WantClue, published under
GPL-3.0. We rewrote it in C++ and changed it in 2026: input checks, pool address handling, saving and
restarting go through this firmware's own code, and the two characteristics that list Wi-Fi networks are our
addition.

### 6.2 ASIC protocols

The ASIC drivers are implementations of our own. Their authors used these projects as references for the
chips' serial protocol, register map and command sequences:

| Our code | Reference | Licence |
|---|---|---|
| `components/asic/bm13xx`, `components/asic/bm1370` | ESP-Miner (https://github.com/bitaxeorg/ESP-Miner): `bm1370.c`, `crc.c`, `serial.c` | GPL-3.0 |
| `components/asic/bm1373` | ESP-Miner-NerdQAxePlus (https://github.com/shufps/ESP-Miner-NerdQAxePlus): `bm1373.cpp`; ESP-Miner-NMAxe (https://github.com/NMminer1024/ESP-Miner-NMAxe): `bm1373.cpp` | GPL-3.0 |
| `components/asic/a3197` | Canaan's `canaan_sdk_for_linux`, Copyright (c) 2026 Canaan Creative Co., Ltd.; cgminer (https://github.com/ckolivas/cgminer) | MIT; GPL-3.0 |

### 6.3 Scoreboard

The best-shares list (`components/mining/share_scoreboard`) and its API take their idea and format from
ESP-Miner's scoreboard. The code is our own.
