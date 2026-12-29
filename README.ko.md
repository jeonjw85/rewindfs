<div align="center">

# rewindfs

**git이 추적하지 않는 파일을 위한 폴더 타임머신**

[![CI](https://github.com/jeonjw85/rewindfs/actions/workflows/ci.yml/badge.svg)](https://github.com/jeonjw85/rewindfs/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
![Platform: macOS 13+ / Windows (ReFS) / Linux (btrfs/XFS)](https://img.shields.io/badge/platform-macOS%2013%2B%20(APFS)%20%7C%20Windows%20(ReFS)%20%7C%20Linux%20(btrfs%2FXFS)-lightgrey)
![Made with C++20](https://img.shields.io/badge/C%2B%2B-20-blue.svg)

[English](README.md) · [한국어](README.ko.md)

</div>

---

copy-on-write 클론(macOS APFS `clonefile`, Windows ReFS 블록 클론, Linux `FICLONE` reflink)으로 폴더 체크포인트를 찍어 두고, 명령 한 줄로 되돌리는 CLI 도구 `rewind`

- 바이너리 하나(`rewind`), 데몬·root·폴더 밖 저장소 없음
- 파일이 바뀔 때만 찍는 `watch` 자동 스냅샷, 명령 직전 체크포인트(`run --rollback`), 수동 핀(`snap --pin`)
- git이 안 보는 파일(빌드 산출물, 데이터, 설정, 실패한 마이그레이션, 방금 지운 스크립트)이 주 대상
- `undo rm -rf`, 실패한 마이그레이션 되돌리기, git 없이 폴더 스냅샷 같은 용도
- 파일 데이터는 플랫폼 클론으로 CoW 공유, APFS 기준 스냅샷마다 드는 비용은 파일당 메타데이터 약 0.3–0.45 KiB(실측 0.23–0.30 KiB)

## 설치

### Homebrew

```console
$ brew install jeonjw85/tap/rewindfs
```

### 설치 스크립트

```console
$ curl -fsSL https://raw.githubusercontent.com/jeonjw85/rewindfs/main/scripts/install.sh | bash
```

- 릴리스 tarball과 `.sha256`을 받아 검증한 뒤 `rewind` 설치(macOS universal tarball 또는 Linux x64 tarball)
- 기본 설치 위치 `/usr/local/bin`, 쓰기 권한 없으면 `~/.local/bin`
- 환경변수 `REWIND_VERSION`(기본 `0.3.1`), `REWIND_INSTALL_DIR`

### 소스 빌드

필요한 것: macOS 13+ / APFS(C++20 지원 Apple Clang), Windows 10/11 + ReFS 볼륨(Dev Drive 등, MSVC C++20 빌드 도구), 또는 Linux + reflink 지원 파일시스템(XFS, btrfs 등, GCC 또는 Clang C++20), CMake 3.24+

```console
$ cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
$ cmake --build build
$ ./build/rewind --version
```

- macOS arm64 + x86_64 universal, Windows x64(`rewind.exe`), Linux x64 바이너리 제공
- macOS·Windows 바이너리는 별도 런타임 의존성 없음, Linux x64 바이너리는 glibc 2.31 이상(Ubuntu 20.04+, Debian 11+)에만 동적 링크(정적 libstdc++/libgcc)
- Linux는 XFS/btrfs 같은 reflink 지원 파일시스템 필요, ext4는 `init`이 거부
- vendored 헤더: nlohmann/json 3.11.3(바이너리에 포함), doctest 2.4.11(테스트 전용)

## 30초 데모

### 실패한 작업 되돌리기: `run --rollback`

```console
$ cd ~/projects/myapp
$ rewind init
$ rewind run --rollback -- ./migrate.sh
rewind: exit 1 — 되돌리려면: rewind restore 20261227T030735Z-b48d
rewind: rolled back to 20261227T030735Z-b48d
$ echo $?
1
```

- 명령 실행 전에 `pre-run` 스냅샷부터 생성
- 0이 아닌 코드로 끝나거나 시그널로 죽으면 `pre-run` 스냅샷으로 자동 복원
- 종료 코드는 자식 코드 그대로(시그널이면 128 + signal)
- 메타데이터에 실행한 명령·종료 코드·걸린 시간 기록

### 삭제한 폴더 복구: `snap --pin` + `restore --path`

```console
$ rewind snap --pin stable -m "before cleanup"
$ rm -rf src
$ rewind restore stable --path src
restored 1 entries from 20261227T030737Z-15ff (backup: 20261227T030738Z-45e4)
$ rewind undo
```

- 스냅샷 인자는 스냅샷 id 또는 핀 이름
- `restore`는 복원 전 현재 상태를 항상 `pre-restore` 스냅샷으로 저장
- 그래서 `rewind undo`(= `restore --last`)는 토글처럼 동작

### 변경 시 자동 스냅샷: `watch`

```console
$ rewind watch
watching /Users/me/projects/myapp (debounce=2000ms, max-wait=30000ms)
[12:07:36] snapshot 20261227T030736Z-2fd8 (auto, 1 events)
```

- FSEvents로 변경을 감지하고, 변경이 멈추면 auto 스냅샷(기본 디바운스 2초, 최대 대기 30초)
- 파일 삭제·이름변경 이벤트가 있으면 직전 스냅샷 id와 복원 힌트 출력
- 포그라운드 전용, launchd 에이전트 없음

## 명령어

`rewind [--root DIR] <command> [options]`

| 명령 | 설명 |
|---|---|
| `init [DIR] [--force] [--no-gitignore]` | `.rewind/` 초기화, 기본 `.rewindignore` 생성, git 저장소면 `.gitignore`에 `.rewind/` 한 줄 추가, 첫 스냅샷 생성 |
| `snap [-m MSG] [--pin NAME] [--force]` | 즉시 스냅샷, `--pin NAME`은 GC에서 보호할 핀 지정, `--force`는 같은 이름 핀 교체 |
| `log [-n N] [--stat] [--json]` | 스냅샷 목록(최신순, 기본 20개). `--stat`은 직전 스냅샷 대비 변경 수, `--json`은 메타 JSON |
| `diff A [B] [--json]` | A에서 B로 바뀐 목록, B 기본값 `current`(현재 폴더) |
| `restore (SNAP \| --last) [--path REL] [--dry-run]` | 전체 또는 `REL`만 복원, 복원 전 `pre-restore` 스냅샷 생성 |
| `undo` | `restore --last`와 동일 |
| `run [--rollback] [-m MSG] [--no-snapshot] -- CMD [ARGS...]` | `pre-run` 스냅샷 후 명령 실행, `--rollback`이면 실패 시 자동 복원 |
| `watch [--debounce MS] [--max-wait MS]` | 변경 감시 후 auto 스냅샷 |
| `gc [--dry-run]` | 보존 정책 적용, 불완전 스냅샷·`.rewind/tmp/*` 정리(핀은 항상 보존) |
| `forget SNAP` | 스냅샷 삭제, 핀 스냅샷은 핀 이름으로만 삭제 가능 |
| `help [command]` | 사용법 출력 |

전역 옵션: `--root DIR`(`--` 앞 어디에나), `--version`, `--help`

### 종료 코드

| 코드 | 의미 |
|---|---|
| `0` | 성공 |
| `1` | 런타임 오류(입출력 실패, 클론 지원 없는 볼륨, 없는 스냅샷, 락 타임아웃 등) |
| `2` | 사용법 오류(모르는 명령·옵션, 인자 부족) |
| 자식 코드 | `run`은 자식 종료 코드 그대로 반환, 시그널 종료는 `128 + signal` |

## 동작 방식

폴더 안 `.rewind/` 아래에 스냅샷과 메타데이터를 모두 보관한다. `snapshots/<id>/tree`에는 폴더 트리 클론, `meta.json`에는 스냅샷 정보, 그 밖에 `config.json`, `tmp/`, `lock`이 들어간다.

스냅샷 트리는 macOS에서 제외 경로가 없는 서브트리를 `clonefile(2)` 한 번으로 통째 복제하고, 제외 경로가 걸린 조상 디렉터리만 내려가며 필터링한다. Windows와 Linux는 파일 단위 클론(ReFS 블록 클론, `FICLONE`)이라 트리를 순회하며 파일을 하나씩 복제한다. `.rewindignore` 규칙은 root 기준이고 세그먼트 안의 `*`만 지원한다. 끝 `/`는 디렉터리, `!`와 `**`는 오류로 처리한다.

`watch`는 macOS에서 FSEvents, Windows에서 `ReadDirectoryChangesW`, Linux에서 `inotify`로 변경을 모아 디바운스 뒤 auto 스냅샷을 찍는다. macOS에서는 자기 스냅샷이 만든 클론 이벤트를 이벤트 id 워터마크로 걸러 낸다. Windows와 Linux 클론은 원본을 수정하지 않으므로 워터마크가 필요 없다.

복원은 현재 상태를 `pre-restore` 스냅샷으로 저장한 뒤 대상 트리를 `.rewind/tmp/`에 스테이징하고, 엔트리 단위 `rename`으로 교체한다. 바뀐 트리는 `.rewind/tmp/trash-*`로 옮겨 두고 `gc`가 정리한다. 전체 복원은 현재 ignore와 스냅샷 `excluded`의 합집합을 건드리지 않고, 중첩된 제외 경로도 스테이징 오버레이로 보존한다.

보존 정책은 최근 20개, 24시간 동안 시간별 최신 1개, 7일 동안 일별 최신 1개이고 핀은 영구 보존한다. 변경 명령은 `.rewind/lock`에 `flock`(EX)을 잡고 읽기는 SH를 쓰며, 최대 2초 기다린 뒤 실패한다.

## 비용 모델·성능

APFS 클론이 아껴 주는 건 파일 데이터이고, 파일마다 메타데이터는 새로 붙음

```
스냅샷 1장 추가 공간 ≈ 스냅샷 파일 수 × 0.3–0.45 KiB
파일 덮어쓰기 추가 공간 ≈ 다시 쓴 바이트 수(스냅샷이 참조하는 동안 옛 블록 유지)
```

측정 환경: Apple M5, 24 GiB RAM, macOS 27.2.1, APFS, Release 빌드

| 시나리오 | 파일 수 | `snap` | `diff` | 전체 복원(`pre-restore` 포함) | 스냅샷 메타데이터 |
|---|---|---|---|---|---|
| 10k × 4 KB | 10,000 | 66–70 ms | 61–63 ms | 185–187 ms | 2.3–2.8 MiB (0.23–0.28 KiB/file) |
| 100k × 1 KB | 100,000 | 748–763 ms | 631–661 ms | 1,964–2,023 ms | 28–30 MiB (0.29–0.30 KiB/file) |
| 200 × 1 MB | 200 | 22–25 ms | 11–13 ms | 76–86 ms | 124–152 KiB(1 MB 덮어쓰기 1,024–1,028 KiB) |

- 전체 복원 시간은 `pre-restore` 스냅샷 + 스테이징 + 스왑 포함, 바뀐 트리 삭제는 `gc`로 미룸
- 5× 회귀 게이트 4개 모두 통과: snap 10k ≤750 ms / restore 10k ≤1,750 ms / snap 100k ≤5,000 ms / restore 100k ≤12,500 ms
- CI는 공유 러너 편차를 감안한 `--check-ci` 게이트 사용: snap 10k ≤5초 / restore 10k ≤10초 / snap 100k ≤20초 / restore 100k ≤30초

## 한계

- macOS 13+ / APFS, Windows 10/11 + ReFS, Linux + reflink 지원 파일시스템(XFS, btrfs 등) 전용, 일반 NTFS와 ext4는 `init`이 거부
- Windows는 4KB 배수 파일만 블록 클론, 작은 파일·비정렬 파일은 복사 fallback이라 파일 수 많은 폴더에서 스냅샷 비용 증가, Windows x64 바이너리는 GitHub Releases의 `rewindfs-v<버전>-windows-x64.zip`으로 제공(`rewind.exe`), 설치 프로그램은 아직 없음
- Linux는 파일 크기 제약 없이 `FICLONE`으로 클론하지만 디렉터리 단위 클론이 없어 파일 수에 비례해 시간이 늘고, 클론 뒤 권한·xattr·atime/mtime을 별도로 복사, Linux x64 바이너리는 GitHub Releases의 `rewindfs-v<버전>-linux-x64.tar.gz`(+`.sha256`)로 제공(glibc 2.31 이상, Ubuntu 20.04 컨테이너 빌드)
- Linux `watch`는 디렉터리마다 inotify watch를 하나씩 잡음, `/proc/sys/fs/inotify/max_user_watches` 한도를 넘으면 경고 후 새 디렉터리를 감시하지 못함, 디렉터리 생성·삭제·이름변경 시 watch 표를 갱신
- Windows에서는 폴더 안 파일이 하나라도 열려 있으면 디렉터리 rename 실패, 복원 전 쓰는 프로세스 정지 필수
- Windows `watch`는 `ReadDirectoryChangesW` 기반(클론 원본 이벤트 워터마크 없음), 포그라운드 전용
- `.rewind/`가 폴더 안에 있어 백업은 아님, 디스크 장애나 폴더 삭제 시 스냅샷도 같이 사라짐
- 하드링크는 별도 파일로 풀림(`nlink = 1`)
- 쓰는 중인 파일은 torn state로 찍힐 수 있음, 일관성이 필요하면 쓰는 프로세스 정지
- 빠른 경로 안의 FIFO는 macOS에서는 APFS가 그대로 복제하고 Linux에서는 권한·시각과 함께 재생성, 소켓·디바이스 노드는 Linux에서 skip, 최상위·느린 경로의 특수 파일은 skip
- 깊이 ≥1의 `.rewind`는 일반 콘텐츠로 취급, 루트 `.rewind/`만 저장소
- ACL·BSD flags 보존 미보장(심링크 대상·권한·xattr·mtime은 macOS·Linux에서 보존·테스트됨, Linux는 `FICLONE` 뒤 메타데이터를 별도 복사하며 심링크 mtime도 보존, 심링크 xattr은 보장하지 않음)
- 복원으로 바뀐 트리는 `.rewind/tmp/trash-*`에 남고 `rewind gc`가 회수, 복원 직후 공간 회수는 `gc` 실행 시
- 복원 전에는 폴더를 쓰는 프로세스 정지 권장
- `watch`는 `auto` 스냅샷 실행 중(자동 GC 포함)과 직후 ~20 ms 사이에 감시 트리 어디서든 발생한 클론형 변경(`cp -c`, `cp -cR`, Finder 복제)을 워터마크로 무시, 다음 비클론 변경 때 스냅샷
- `.rewindignore` 변경과 감시 루트 삭제·이름변경은 `watch` 재시작 필요(Linux에서는 감시 루트가 삭제·이동되면 `watch`가 오류로 종료)
- `watch`는 포그라운드 전용, launchd 에이전트 없음
- `undo`/`restore --last`는 토글, 복원 전에 `pre-restore` 스냅샷을 먼저 만들기 때문
- `restore --path DIR`은 `.rewindignore`를 무시하고 디렉터리 전체를 교체, 제외 하위 경로(`node_modules/` 등)는 이전 디렉터리와 함께 `trash-*`로 이동하고 `gc`가 회수(전체 복원은 제외 경로 보존)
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

CI는 macOS 4개 잡(test, ASan/UBSan, universal, bench), Windows ReFS VHD 잡, Linux XFS loop 볼륨 잡으로 구성된다. 릴리스 워크플로는 macOS tarball·Homebrew formula와 Windows x64 zip, Linux x64 tarball(+`.sha256`)을 게시한다.

## 더 보기

- [English README](README.md)
- [CHANGELOG.md](CHANGELOG.md)
- [LICENSE](LICENSE) (MIT)
