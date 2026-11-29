# nnstreamer 소프트웨어 설계

:twisted_rightwards_arrows: Neural Network (NN) Streamer, Stream Processing Paradigm for Neural Network Apps/Devices.


### 실행과 구성

`meson.build`, `Documentation/gen-md-toc.sh`, `jni/prepare_tflite.sh`, `packaging/run_unittests_binaries.sh`, `packaging/test_run_unittests_binaries.sh`, `tools/cuda-version.sh`, `tools/dali-config.sh`, `tools/executorch-install.sh`

### 코드에서 찾을 수 있는 동작

| 구현 위치 | 함수 또는 타입 |
|---|---|
| `tools/nnstreamer-toolkit.py` | `PyApp` |

### 소스 배치

추적 파일이 있는 주요 경로는 `gst/`, `ext/`, `Documentation/`, `tools/`, `debian/`, `jni/`, `packaging/`입니다.

### 변경 검증

관련 검사는 `.github/actions/check-rebuild/test_check_if_rebuild_requires.sh`, `.github/workflows/docker_build_test.yml`, `.github/workflows/static.check.scripts/test_debian_control.sh`, `.github/workflows/static.check.scripts/test_debian_rules_series.sh`, `.github/workflows/static.check.scripts/test_doxygen_tag.sh`, `.github/workflows/static.check.scripts/test_meson_version.sh`, `.github/workflows/static.check.scripts/test_prohibited_words.sh`에서 확인할 수 있습니다.

### 관련 프로젝트 문서

`AGENTS.md`, `CONTRIBUTING.md`, `Documentation/contributing.md`

### 적용 문서

- `AGENTS.md` (48행)
- `CONTRIBUTING.md` (113행)
- `Documentation/contributing.md` (78행)

검토 기준 커밋은 `56be9039ff8d795acf6461046c1892d32e5594ff`입니다.
