# HiCar M3 安装包与源码索引

按 GitHub 归档顺序列出 33 份不同内容。两仓当前保留 23 份文件，另有 10 份被同名更新覆盖。请用 [JSON 清单](M3-SOURCES.json) 中的完整 SHA-256 区分版本。表内归档提交和源码提交均指向 GitHub，Gitee 的提交号不同。

“源码”列给出与改动记录对应的接收端和 consumer 代码快照。脚本见各归档包内的 install.sh 和 files/scripts。记录依据为源码变更日志、归档提交说明以及包内实测摘要。“双摘要”表示两个可执行文件的 SHA-256 均见于对应源码日志或归档提交说明。证据不足时标为推定。历史构建未逐一重编译，不能据此保证可重复构建。

- v17 归档时的源码为 797fbb4，后续 [fdcc01e](https://github.com/LF2023/er6car/commit/fdcc01e32c15bb3fd75cf60f881a8aa4fff098b4) 仅更新测试和说明。v12 至 v14 沿用 v11 的两个二进制文件。
- 独立的 hellocar-linux 双架构包使用 fc4eae2f，见 [原始验证记录](hellocar-validation.json)。该记录不代表 M3 的测试结果。
- 运行库及其来源见[第三方声明](../THIRD_PARTY_NOTICES.md)。本表提供版本追溯，安装和更新仍使用 [update.json](../update.json)。

| 文件标识（省略 er6-hellocar-m3- 和 .tar.gz） | SHA-256 前 12 位 | 归档 | 源码 | 依据 | 状态 |
| --- | --- | --- | --- | --- | --- |
| 20261219 | `d1378f016c63` | [1a9881a4](https://github.com/LF2023/er6car/commit/1a9881a455eadf9783e11040495e18760aadfac1) | [751d5dab](https://github.com/LF2023/er6car/commit/751d5dab5d8f2c3cb8b3f9577e7ae3092beebf3a) | 推定 | 已替换 |
| 20261219 | `28af51f4a385` | [4674857d](https://github.com/LF2023/er6car/commit/4674857d3bc97acc11bbb65c4bf7ae67e6f11ddf) | [5be43b3f](https://github.com/LF2023/er6car/commit/5be43b3fbc4977c60b5b8104e3719fa02770ee7d) | 推定 | 已替换 |
| 20261219 | `b9e83d02513f` | [65cb94bf](https://github.com/LF2023/er6car/commit/65cb94bfe0be5845ee2135b321caca8e9c90fb5c) | [1aa4236b](https://github.com/LF2023/er6car/commit/1aa4236b7b40ef3216c73509ccb392ec11ea0eb0) | 双摘要 | 已替换 |
| 20261219 | `93afc6791acb` | [c0d31cb0](https://github.com/LF2023/er6car/commit/c0d31cb001b2e06dbbe053de8d1aa86c7ee427ef) | [76ec02e7](https://github.com/LF2023/er6car/commit/76ec02e7d649139b00649304506caa8eda943075) | 双摘要 | 已替换 |
| 20261219 | `775c6e62549e` | [9ec84dce](https://github.com/LF2023/er6car/commit/9ec84dcea36b0a1309300b3efaa51051d606b83a) | [ab106885](https://github.com/LF2023/er6car/commit/ab1068855db3c55ae1a7be9082a9edd0eaff38a8) | 双摘要 | 已替换 |
| 20261219 | `008d06868ae4` | [f2e0c9f2](https://github.com/LF2023/er6car/commit/f2e0c9f26d11337d5844195dffee897927d54990) | [aa7a7f2b](https://github.com/LF2023/er6car/commit/aa7a7f2b8ef838fde8ebc7533f99442a7e574b5d) | 双摘要 | 已替换 |
| 20261219 | `159ff68db002` | [9215cc53](https://github.com/LF2023/er6car/commit/9215cc530bc2b7830d5279142e1268ca6db8f69c) | [32de1020](https://github.com/LF2023/er6car/commit/32de1020aaf6645a7a00ed69784468c03fcf3a6b) | 双摘要 | 在库 |
| 20261220 | `4504d7439338` | [34a646e0](https://github.com/LF2023/er6car/commit/34a646e0b149f3013bf9fad4c1f9ef12742a20d3) | [6bc82ff8](https://github.com/LF2023/er6car/commit/6bc82ff8ddf9cbc022cb7b603e926cf994a59ced) | 双摘要 | 在库 |
| 20261220b | `f13d48556a4f` | [1c946aa5](https://github.com/LF2023/er6car/commit/1c946aa593e48525e66f1de12f975728344c82da) | [b403e4a2](https://github.com/LF2023/er6car/commit/b403e4a28ce9e08cfb86b3443a11b223a0502e35) | 双摘要 | 在库 |
| 20261220c | `1856b1b6fba2` | [db6cef0e](https://github.com/LF2023/er6car/commit/db6cef0e11ee11c20620733ab07803025eae36e8) | [13993069](https://github.com/LF2023/er6car/commit/1399306907761ef2ce2be2757117dac3646c2e95) | 双摘要 | 在库 |
| 20261220d | `adb2ae562aa5` | [54f3ec47](https://github.com/LF2023/er6car/commit/54f3ec479c62beb13cfd4a2391834d8bbd49e156) | [42cdd4bd](https://github.com/LF2023/er6car/commit/42cdd4bd8660ec33b7c62657325d311acbe6e18d) | 双摘要 | 在库 |
| 20261220e | `3b8364d9559d` | [24f85edd](https://github.com/LF2023/er6car/commit/24f85edd78a327bbb0ea7a48626e870acd9c664c) | [fce5a02e](https://github.com/LF2023/er6car/commit/fce5a02e429c1e00de54165f245a8c359a27dd0c) | 双摘要 | 在库 |
| 20261220f | `e2d448f5a38c` | [56c92241](https://github.com/LF2023/er6car/commit/56c9224199356d35787856a636cea5c86e53a8a0) | [fce5a02e](https://github.com/LF2023/er6car/commit/fce5a02e429c1e00de54165f245a8c359a27dd0c) | 双摘要 | 在库 |
| 20261220g | `7a9b17919747` | [2514fe9b](https://github.com/LF2023/er6car/commit/2514fe9b089f712e2b58a2eb7327d7f5dc344414) | [fce5a02e](https://github.com/LF2023/er6car/commit/fce5a02e429c1e00de54165f245a8c359a27dd0c) | 双摘要 | 在库 |
| 20261220h | `7317df5ab4a4` | [504e7960](https://github.com/LF2023/er6car/commit/504e79608b59f2f231f8a466876704818a575314) | [fce5a02e](https://github.com/LF2023/er6car/commit/fce5a02e429c1e00de54165f245a8c359a27dd0c) | 双摘要 | 在库 |
| 20261220i | `30e81e6acff9` | [20dea0bd](https://github.com/LF2023/er6car/commit/20dea0bdfc46f08a590e68ba0f3045328c0c24b0) | [59787ba7](https://github.com/LF2023/er6car/commit/59787ba7a728a8cb34cd8906cffb3f8056ed8972) | 双摘要 | 在库 |
| 20261220j | `892d20235d71` | [5e0c1a40](https://github.com/LF2023/er6car/commit/5e0c1a40ae8d67dc27ce5d144e78374ecd87e4dc) | [c2510470](https://github.com/LF2023/er6car/commit/c25104701df6278fbbdef5a1adc53c41ffaf3c1a) | 双摘要 | 在库 |
| 20261220k | `73a1c4936c5b` | [45a7f04d](https://github.com/LF2023/er6car/commit/45a7f04dd23939dfba5cce2c1854aa6cdffc870a) | [865ff571](https://github.com/LF2023/er6car/commit/865ff571e6985b461c5e09eb516f582911e926e5) | 双摘要 | 在库 |
| 20261220l | `96a0bffc5e5b` | [491432ae](https://github.com/LF2023/er6car/commit/491432ae5748f6004c2009b1e4909e81bace79a4) | [026cb439](https://github.com/LF2023/er6car/commit/026cb439abf5a0c4bd27c0b15de4b44ed853fbb5) | 双摘要 | 在库 |
| 20261220m | `011f899789b6` | [28061dd1](https://github.com/LF2023/er6car/commit/28061dd1d3fde01d2185e6a2482dce810f0abb47) | [1965f0bb](https://github.com/LF2023/er6car/commit/1965f0bbcb67244a50187317471d41c128d4aec8) | 双摘要 | 在库 |
| 20261220n | `66739045b24d` | [ec43d583](https://github.com/LF2023/er6car/commit/ec43d583d09d62347182610ebdde546f1a2dc2ac) | [5ab78bcc](https://github.com/LF2023/er6car/commit/5ab78bcc77fd2cc47bedab51a2aededd2f93d50b) | 双摘要 | 在库 |
| 20261220o | `ed285023fa1f` | [09017b22](https://github.com/LF2023/er6car/commit/09017b2298a1ed743a1867fdb7327f7f5a8b76da) | [c75f027d](https://github.com/LF2023/er6car/commit/c75f027d98f5c84a3fb61beff20dbc5f4a84e9c0) | 双摘要 | 在库 |
| 20261220p | `e98485045d72` | [46d6a249](https://github.com/LF2023/er6car/commit/46d6a24997c1614c5a6a241f430bb5c2aa5e46d8) | [d0503789](https://github.com/LF2023/er6car/commit/d0503789dac96a973d6e1d87a8712dc7fa2ae5e1) | 双摘要 | 在库 |
| 20261221q | `689cf71f80f4` | [7ae73471](https://github.com/LF2023/er6car/commit/7ae734716e58f6052fb1ed8b7a4397b39ada61cf) | [8e1553eb](https://github.com/LF2023/er6car/commit/8e1553eb282f12f81a6d603c40d39918197da33c) | 双摘要 | 在库 |
| 20261221r | `34ae21a209f7` | [ac78dcad](https://github.com/LF2023/er6car/commit/ac78dcaded2371402d8b6210df8374b48f9b54ed) | [f9975eb9](https://github.com/LF2023/er6car/commit/f9975eb95d7133714391344fb394d9ba836ad0ef) | 双摘要 | 在库 |
| 20261221s | `e6340abbdb89` | [0b49352c](https://github.com/LF2023/er6car/commit/0b49352cbf124a09845af2f99a4736cf7ddc7d6b) | [2f4d1afd](https://github.com/LF2023/er6car/commit/2f4d1afd6ef249a5abf3582f4dc83267175b2f10) | 双摘要 | 已替换 |
| 20261221s | `04c38b32245e` | [6ccd4b7b](https://github.com/LF2023/er6car/commit/6ccd4b7b3f733f73426f0117a8eb10c50c8bbc68) | [f3250a02](https://github.com/LF2023/er6car/commit/f3250a020fe605b647d4d9924516e7af8de5a749) | 双摘要 | 已替换 |
| 20261221s | `5471bb3e9baa` | [2c6d9149](https://github.com/LF2023/er6car/commit/2c6d9149f1960628e1f8d839df1a6076561d25d1) | [4e383dc5](https://github.com/LF2023/er6car/commit/4e383dc5c88715229549a18ab00c3a75d70aceea) | 双摘要 | 已替换 |
| 20261221s | `9edfc482ae84` | [8d04d05b](https://github.com/LF2023/er6car/commit/8d04d05b33e8434e97b1209f98f037548ced199a) | [135b9844](https://github.com/LF2023/er6car/commit/135b98447f11b2ec093d0fa0eee1f81492e8bac9) | 双摘要 | 已替换 |
| 20261221s | `39eb2e70c7e4` | [13c774cf](https://github.com/LF2023/er6car/commit/13c774cf94f5f75f9bdc870aaa94d6143f87ee91) | [68cef545](https://github.com/LF2023/er6car/commit/68cef5450af690866c130a3d386203ae5d47caf5) | 双摘要 | 在库 |
| 20261221t | `5a6be28f4ba5` | [b34a3179](https://github.com/LF2023/er6car/commit/b34a3179bca5e11552e5831ba673995db404d4f8) | [ff906e01](https://github.com/LF2023/er6car/commit/ff906e0174a0d9837599d7dbf7348ee61952c1cf) | 双摘要 | 在库 |
| 20261221v16 | `3864b37d3f68` | [2ea37932](https://github.com/LF2023/er6car/commit/2ea37932f25672b52e6699a95e891be357b5fe21) | [3da880d2](https://github.com/LF2023/er6car/commit/3da880d20b4a999589e8a6468d85c4695821ead5) | 双摘要 | 在库 |
| 20261222v17 | `a93161dca083` | [c8c5cba3](https://github.com/LF2023/er6car/commit/c8c5cba3eebe0041eeea3c211a9ac66bccd40d96) | [797fbb4f](https://github.com/LF2023/er6car/commit/797fbb4ff415bf747afb8eed2cb0ee8badfd273b) | 双摘要 | 在库 |
