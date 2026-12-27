# rewindfs

[English README](README.md)

**rewindfs**는 macOS APFS의 copy-on-write 클론(`clonefile`)으로 폴더 체크포인트를 만들고, 파일이 바뀔 때만 또는 사고 직전에 자동으로 찍어 두었다가 명령 한 줄로 되돌리는 단일 바이너리 CLI(`rewind`)임

git이 추적하지 않는 파일(빌드 산출물, 데이터, 설정, 실패한 마이그레이션, 방금 지운 스크립트)을 위한 폴더 타임머신

- 주요 용도: `undo rm -rf`, 실패한 마이그레이션 되돌리기, git 없이 폴더 스냅샷
- 파일 데이터는 APFS CoW로 공유되어 스냅샷마다 추가 비용 거의 없음
- 스냅샷당 추가 비용은 파일당 메타데이터 약 0.3–0.45 KiB(실측 0.23–0.30 KiB)
- 데몬 없음, root 불필요, 폴더 밖 저장소 없음

## 설치

### Homebrew

```console
$ brew install jeonjw85/tap/rewindfs
```

### 원라인 설치 스크립트

```console
$ curl -fsSL https://raw.githubusercontent.com/jeonjw85/rewindfs/main/scripts/install.sh | bash
```

- 릴리스 tarball과 `.sha256`을 내려받아 `shasum -a 256 -c`로 검증 후 `rewind` 설치
- 설치 경로 기본값 `/usr/local/bin`, 쓰기 불가 시 `~/.local/bin`
- 환경변수: `REWIND_VERSION`(기본 `0.1.0`), `REWIND_INSTALL_DIR`

### 소스 빌드

요구사항: macOS 13+ / APFS, C++20 지원 Apple Clang, CMake 3.24+

```console
$ cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
$ cmake --build build
$ ./build/rewind --version
```

- universal 바이너리(arm64 + x86_64), 런타임 의존성 없음
- vendored 헤더 2개: nlohmann/json 3.11.3(바이너리에 포함), doctest 2.4.11(테스트 전용)

## 30초 데모

### 실패한 작업 되돌리기 — `run --rollback`

```console
$ cd ~/projects/myapp
$ rewind init
$ rewind run --rollback -- ./migrate.sh
rewind: exit 1 — 되돌리려면: rewind restore 20261227T030735Z-b48d
rewind: rolled back to 20261227T030735Z-b48d
$ echo $?
1
```

- 실행 전 `pre-run` 스냅샷 생성 후 명령 실행
- 비정상 종료(0이 아닌 코드 또는 시그널) 시 `pre-run` 스냅샷으로 자동 복원
- 종료 코드는 자식의 코드 그대로 전달
- 명령·종료 코드·실행 시간은 스냅샷 메타데이터에 기록

### 삭제한 폴더 복구 — `snap --pin` + `restore --path`

```console
$ rewind snap --pin stable -m "before cleanup"
$ rm -rf src
$ rewind restore stable --path src
restored 1 entries from 20261227T030737Z-15ff (backup: 20261227T030738Z-45e4)
$ rewind undo
```

- 스냅샷 인자는 스냅샷 id 또는 핀 이름
- `restore`는 항상 복원 전 현재 상태를 `pre-restore` 스냅샷으로 저장
- 따라서 `rewind undo`(= `restore --last`)는 토글처럼 동작

### 변경 시 자동 스냅샷 — `watch`

```console
$ rewind watch
watching /Users/me/projects/myapp (debounce=2000ms, max-wait=30000ms)
[12:07:36] snapshot 20261227T030736Z-2fd8 (auto, 1 events)
```

- FSEvents로 변경 감지, 변경이 멈추면 auto 스냅샷(기본 디바운스 2초, 최대 대기 30초)
- 파일 삭제·이름변경 이벤트가 있으면 직전 스냅샷 id와 복원 힌트 출력
- 포그라운드 전용(launchd 에이전트 없음)

## 명령어

`rewind [--root DIR] <command> [options]`

| 명령 | 설명 |
|---|---|
| `init [DIR] [--force] [--no-gitignore]` | `.rewind/` 초기화, 기본 `.rewindignore` 생성, git 저장소면 `.gitignore`에 `.rewind/` 추가, 첫 스냅샷 생성 |
| `snap [-m MSG] [--pin NAME] [--force]` | 지금 스냅샷, `--pin`으로 이름 고정(GC 대상 제외), `--force`로 기존 핀 대체 |
| `log [-n N] [--stat] [--json]` | 스냅샷 목록(최신순, 기본 20개), `--stat`은 직전 스냅샷 대비 변경 수, `--json`은 메타 JSON |
| `diff A [B] [--json]` | A → B 변경 목록, B 기본값은 `current`(현재 폴더) |
| `restore (SNAP \| --last) [--path REL] [--dry-run]` | 전체 또는 `REL`만 복원, 복원 전 `pre-restore` 스냅샷 생성 |
| `undo` | `restore --last` 축약 |
| `run [--rollback] [-m MSG] [--no-snapshot] -- CMD [ARGS...]` | 실행 전 `pre-run` 스냅샷 생성 후 명령 실행, `--rollback`은 실패 시 자동 복원 |
| `watch [--debounce MS] [--max-wait MS]` | 변경 감시 후 auto 스냅샷 |
| `gc [--dry-run]` | 보존 정책 적용, 불완전 스냅샷·`.rewind/tmp/*` 정리(핀은 항상 보존) |
| `forget SNAP` | 스냅샷 삭제(핀 스냅샷은 핀 이름으로만 삭제 가능) |
| `help [command]` | 사용법 출력 |

**전역 옵션**: `--root DIR`(`--` 앞 어디에나), `--version`, `--help`

**종료 코드**

| 코드 | 의미 |
|---|---|
| `0` | 성공 |
| `1` | 런타임 오류(입출력 실패, APFS 아님, 없는 스냅샷, 락 타임아웃 등) |
| `2` | 사용법 오류(모르는 명령/옵션, 인자 부족) |
| 자식 코드 | `run`은 자식 종료 코드를 그대로 반환, 시그널 종료는 `128 + signal` |

## 동작 방식

- **저장 위치**: 폴더 안 `.rewind/` 하나에 모두 저장 — `snapshots/<id>/{meta.json,tree/}`, `config.json`, `tmp/`, `lock`
- **스냅샷**: 제외 경로가 없는 서브트리는 `clonefile(2)` 한 번으로 복제, 제외 경로의 조상 디렉터리만 순회하며 필터링
- **변경 감지**: `watch`는 FSEvents + 디바운스, 자기 스냅샷이 만든 클론 이벤트는 이벤트 id 워터마크로 무시
- **제외**: `.rewindignore`는 root 고정, 세그먼트 안 `*`만 지원, 끝 `/`는 디렉터리, `!`·`**`는 오류
- **복원**: 현재 상태를 `pre-restore`로 스냅샷 → 대상 트리를 `.rewind/tmp/`에 스테이징 → 엔트리 단위 `rename` 교체 → 바뀐 트리는 `.rewind/tmp/trash-*`로 이동 후 `gc`가 정리
- **제외 경로 보존**: 전체 복원은 현재 ignore ∪ 스냅샷 `excluded` 합집합을 건드리지 않음(중첩 제외 경로도 스테이징 오버레이로 보존)
- **보존 정책**: 최근 20개 + 24시간 시간별 최신 1개 + 7일 일별 최신 1개, 핀은 영구 보존
- **동시성**: 변경 명령은 `.rewind/lock`에 `flock`(EX), 읽기는 SH, 최대 2초 대기 후 실패

## 비용 모델·성능

APFS 클론은 **파일 데이터**를 공유하지만 **메타데이터**는 파일마다 붙음

```
스냅샷 1장 추가 공간 ≈ 스냅샷 파일 수 × 0.3–0.45 KiB
파일 덮어쓰기 추가 공간 ≈ 다시 쓴 바이트 수(스냅샷이 참조하는 동안 옛 블록 유지)
```

Apple M5 / 24 GiB / macOS 27.2.1 / APFS, Release 빌드 실측

| 시나리오 | 파일 수 | `snap` | `diff` | 전체 복원(`pre-restore` 포함) | 스냅샷 메타데이터 |
|---|---|---|---|---|---|
| 10k × 4 KB | 10,000 | 66–70 ms | 61–63 ms | 185–187 ms | 2.3–2.8 MiB (0.23–0.28 KiB/file) |
| 100k × 1 KB | 100,000 | 748–763 ms | 631–661 ms | 1,964–2,023 ms | 28–30 MiB (0.29–0.30 KiB/file) |
| 200 × 1 MB | 200 | 22–25 ms | 11–13 ms | 76–86 ms | 124–152 KiB(1 MB 덮어쓰기 1,024–1,028 KiB) |

- 전체 복원 시간은 `pre-restore` 스냅샷 + 스테이징 + 스왑 포함(바뀐 트리 삭제는 `gc`로 위임)
- 벤치 회귀 게이트 4개(5× DoD) 모두 통과: snap 10k ≤750 ms / restore 10k ≤1,750 ms / snap 100k ≤5,000 ms / restore 100k ≤12,500 ms

## 한계

- macOS 13+ / APFS 전용(리눅스 지원은 v0.2)
- `.rewind/`가 폴더 안에 있어 백업 용도가 아님 — 디스크 장애·폴더 삭제 시 스냅샷도 함께 사라짐
- 하드링크는 별도 파일로 풀림(`nlink = 1`)
- 쓰는 중인 파일은 torn state로 찍힐 수 있음 — 일관성이 필요하면 쓰는 프로세스 정지
- 빠른 경로(통째 `clonefile`) 안의 특수 파일은 APFS가 그대로 복제, 최상위·느린 경로의 특수 파일은 skip
- 깊이 ≥1의 `.rewind`는 일반 콘텐츠로 취급(루트 `.rewind/`만 저장소)
- ACL·BSD flags 보존 미보장(심링크·권한·xattr·mtime은 보존·테스트됨)
- 복원으로 바뀐 트리는 `.rewind/tmp/trash-*`에 남고 `rewind gc`가 회수 — 복원 직후 공간 회수는 `gc` 실행 시
- 복원 전에는 폴더를 쓰는 프로세스 정지 권장
- `watch`는 `auto` 스냅샷 실행 중(자동 GC 포함)과 직후 ~20 ms 사이에 감시 트리 어디서든 발생한 클론형 변경(`cp -c`, `cp -cR`, Finder 복제)을 워터마크로 무시 — 다음 비클론 변경 때 스냅샷
- `.rewindignore` 변경과 감시 루트 삭제·이름변경은 `watch` 재시작 필요
- `watch`는 포그라운드 전용(launchd 에이전트 없음)
- `undo`/`restore --last`는 토글 — 복원 전 `pre-restore` 스냅샷을 먼저 만들기 때문
- `restore --path DIR`은 `.rewindignore`를 무시하고 디렉터리 전체를 교체 — 제외 하위 경로(`node_modules/` 등)는 이전 디렉터리와 함께 `trash-*`로 이동하고 `gc`가 회수(전체 복원은 제외 경로 보존)
- 일부 상태 메시지는 한국어 전용(`되돌리려면: …` 등)

## 개발

```console
# Debug 빌드 + 테스트
$ cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug && cmake --build build
$ ctest --test-dir build --output-on-failure

# ASan + UBSan
$ cmake -S . -B build-asan -DREWIND_SANITIZE=ON && cmake --build build-asan
$ ctest --test-dir build-asan --output-on-failure

# Release 벤치 + 5× 게이트
$ cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release && cmake --build build-release --target rewind_bench
$ ./build-release/rewind_bench --check

# 자기검증 데모
$ REWIND_BIN=build/rewind scripts/demo.sh

# universal 릴리스 산출물(dist/)
$ REWIND_REPO_SLUG=jeonjw85/rewindfs scripts/release.sh
```

## 더 보기

- [English README](README.md)
- [CHANGELOG.md](CHANGELOG.md)
- [LICENSE](LICENSE) (MIT)
- [docs](docs)
- 설계·구현 문서: ``, ``
