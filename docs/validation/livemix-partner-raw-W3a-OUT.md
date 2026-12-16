# LiveMix 합방 상대 원음을 레코딩 테이크에 기록한 결과 W3a

기준 커밋 `542ee601` · 작업 폴더 `gocue-lmpartner` · 가지 `livemix-partner-raw`

## 범위

레코딩 창의 상대 목록과 실제 합방 세션을 연결했다. 녹음할 때 로컬 마이크와 상대 원음을 같은 장치 블록의 한 FIFO 예약에 쓴다. 두 엔진을 네이티브 UDP 루프백으로 연결한 시험에서 채널 플러그인이 마이크 입력을 다른 톤으로 완전히 바꾼 상태로 녹음했다. 상대 스테레오 WAV를 다시 읽은 결과 원음 패킷만 재생한 기준본과 좌우 정수 PCM24가 일치했다.

방 서버, HTTP 능력, v1, v2 offer·roster, 웹 클라이언트, 사이트, W1a 송신부, W1b 재생기, 레코딩 창 화면과 번역은 수정하지 않았다. `MainComponent`에는 연결과 해제에 필요한 코드만 추가했다.

## 파일과 함수

| 파일 | 바꾼 부분 |
|---|---|
| `livemix/src/CollabPartnerDirectory.h/.cpp` | `studio::PartnerDirectory` 구현을 추가했다. `peers`, `request`, `stop`, `state`가 세션을 호출하고 `readEntries`, `Entry::operator==`, `timerCallback`이 알림을 관리한다. |
| `livemix/src/CollabSession.h/.cpp` | `applyRoster`에서 상대 연결 번호를 정하고 `getStudioPeers`에서 그 번호와 현재 Studio 요청 핸들을 제공한다. |
| `livemix/src/MixEngine.h/.cpp` | `renderBlock`에서 Studio 재생과 녹음 확정을 분리했다. `finishOutput`은 렌더를 마친 `RenderedSources`를 받는다. |
| `livemix/src/studio/StudioPartners.h` | `PartnerRawBlock`에 보정·무음 수를 추가하고 `PartnerTakeQuality`에 재생기 내부 집계를 추가했다. |
| `livemix/src/studio/StudioEngine.cpp` | `Capture::Target`, `partnerInput`, `quality`에 두 누계와 조회를 추가했다. 기존 신원·길이 검증과 `commit`의 블록 누락 처리는 유지했다. |
| `livemix/src/ui/MainComponent.h/.cpp` | `setCollabSession`, `getStudioWindow`, 소멸자에서 상대 목록의 소유와 컨트롤러 연결을 담당한다. |
| `CMakeLists.txt`, `tests/CMakeLists.txt` | 연결 클래스와 새 시험을 빌드에 등록했다. |
| `tests/LiveMixCollabStudioTests.cpp` | 두 엔진과 실제 컨트롤러의 테이크, 장치 재시작, 웹, 중지·종료, 앱 수명과 실시간 경로를 시험한다. |
| `tests/LiveMixCollabSessionTests.cpp`, `tests/LiveMixCollabSessionFixtures.h` | 기존 루프백 세션 시험의 모의 방 서버, 웹 엔드포인트, 임시 폴더와 세션 준비 코드를 공용 헤더로 옮겼다. 테스트용 웹 마이크에 시변 신호를 넣을 수 있다. |
| `tests/LiveMixCollabSourcesTests.cpp`, `tests/LiveMixCollabTestHelpers.h` | 기존 수명 잠금 검사 도구를 공용 헤더로 옮겨 전체 녹음 콜백에서도 사용한다. |

## 목록과 요청 상태

### 목록의 지원 상태

`CollabPartnerDirectory::peers`는 `getStudioPeers` 결과에서 참가자 번호, 양끝 공백만 뺀 원래 닉네임, 웹 여부, 연결 여부, `streamEpoch`, `connection`을 반환한다. 연결 번호는 로컬에서 증가하는 값이다. 같은 방에서 동일한 참가자 번호와 종류가 연속으로 연결돼 있으면 epoch가 바뀌어도 유지한다. 퇴장 후 재입장 또는 방 변경에는 새 번호를 쓴다. 서버나 전송 패킷에 추가 필드는 없다.

| 우선순위대로 적용하는 조건 | `PartnerStatus` |
|---|---|
| 연결 안 됨 또는 `left` | `disconnected`, `connected=false` |
| 연결 상태이며 현재 Studio 요청 핸들이 있음 | `readyToArm` 유지. 요청 진행·복구·실패는 아래 요청 상태에 반영 |
| `available`, `web` | `readyToArm` |
| `noResponse` | `unsupportedLegacy` |
| `legacy` | `updateRequired` |
| `hostLegacy` | `hostUpdateRequired` |
| `checking` 및 나머지 미확인 값 | `checkingSupport` |

W2 컨트롤러는 목록의 지원 상태를 요청 상태보다 우선한다. 요청이 살아 있는 동안 명단 ACK와 epoch 갱신에 따른 지원 재확인이 트랙의 준비 상태를 덮어쓰지 않도록 했다. `canArm`, `canDisarm`, 준비되지 않은 입력의 epoch 0 규칙은 그대로다.

### 요청별 상태

`request`와 `stop`은 각각 `requestPartnerRaw`와 `stopPartnerRaw`를 호출한다. 0은 실패다. `state`는 매번 현재 `getPartnerRawState(id, handle)`를 조회한다. 녹음 시작 직전의 두 차례 확인에도 이 경로를 사용한다.

| 세션 값 | Studio 상태 | 실패 이유 |
|---|---|---|
| 핸들이 0, 참가자·핸들 불일치, 이전·대체된 핸들 | `disconnected` | `none` |
| `approved` 또는 `web`, 재생 상태 `receiving` | `receiving` | `none` |
| `approved`·`web`·`requesting` 중 재생 상태 `recovering` | `recovering` | `none` |
| `approved` 또는 `web`, 아직 준비 중 | `buffering` | `none` |
| 그 밖의 `requesting` | `requesting` | `none` |
| `noResponse` 또는 실패 사유 `expired` | `requestFailed` | `timeout` |
| 그 밖의 `rejected` | `requestFailed` | `rejected` |
| 요청 중 `legacy` 또는 `hostLegacy` | `requestFailed` | `unsupported` 또는 `hostUnsupported` |
| `stopped`·`left`·빈 값·나머지 | `disconnected` | `none` |

현재 요청에는 `sourceEpoch`를 `streamEpoch`로 전달한다. `missingFrames`, `concealedFrames`, `latePackets`, `lossPercent`, `longestGapMs`는 W1b의 `playout` 값을 그대로 사용한다. 같은 epoch의 패킷 손실 중에는 W1b가 유지하는 `receiving`을 그대로 돌려준다. 거절·만료·정지 상태에서 이전 재생기 이력으로 녹음을 허용하지 않는다.

### 변경 알림과 수명

- 메시지 스레드의 20Hz 타이머가 직전 값과 비교한다. 명단·지원·연결 번호·epoch·핸들·요청 상태·사유·위 다섯 손실 값 중 하나라도 달라졌을 때만 `partnerChanges.sendChangeMessage()`를 호출한다. 정상 수신 프레임 누계와 피크는 비교에서 제외했다. 손실 뒤 비율이 달라지면 새 통계도 전달한다.
- 조회는 일반 미터를 소비하지 않는다. 원음이 오기 전 동일한 상태에서 세션이 반복해서 보내는 알림이 상대 목록으로 다시 전달되지 않는지 검사했다.
- `MainComponent.cpp` 945–953줄에서 세션 교체 시 기존 디렉터리를 해제하기 전에 컨트롤러 연결을 끊는다. 레코딩 창이 나중에 만들어지면 1598줄에서 연결한다. 종료 시 243–244줄에서 창·컨트롤러를 먼저 파괴하고 디렉터리를 해제한다. 앱은 `Main.cpp` 383·394줄 순서로 주 창을 없앤 다음 세션을 해제한다.
- ● 끔, 저장 질문 전 `cancelPartnerRequests`, 레코딩 창 닫기, 컨트롤러 해제는 W2의 기존 취소 경로를 사용한다. 합방 퇴장과 방장 종료는 W1a의 요청 정리와 연결 해제를 따른다.

## MixEngine의 장치 블록 처리 순서

줄 번호는 이 작업 트리의 `livemix/src/MixEngine.cpp` 기준이다. 장치가 준비 크기보다 크게 호출하면 아래 순서를 분할한 각 블록마다 실행한다.

| 순서 | 줄 | 처리 |
|---|---|---|
| 1 | 841 | `studioEngine.beginChunk`로 모든 녹음 트랙에 한 FIFO 예약을 확보하고 장치 입력을 받는다. |
| 2 | 853–854 | `copyDeviceInput` 직후 `captureRaw`로 로컬 마이크를 캡처한다. |
| 3 | 861–871 | W1a의 ON·뮤트 램프를 적용해 송신 원음을 합산한다. |
| 4 | 903–1109 | 채널 처리와 라우팅, 마스터, LUFS, OBS를 수행한다. |
| 5 | 1110 | `renderPlaybackChunk`로 레코딩 재생을 만든다. |
| 6 | 1111–1122 | 기존 송신 소리를 구성하고 `collab.pushLocal`에 별도 송신 원음을 함께 넘긴다. |
| 7 | 1123–1133 | 기존 마스터 모니터와 녹음 재생 출력을 장치 경로에 더한다. |
| 8 | 1134–1144 | `renderSources(n)` 한 번으로 받은 `sources.raw`만 Studio용 블록으로 옮겨 `capturePartnerRaw`를 호출한다. |
| 9 | 1145 | `commitChunk`에서 트랙 전체를 함께 확정하고 재생 위치를 전진시킨다. |
| 10 | 1146, 715–748 | `finishOutput`이 같은 렌더 결과를 받아 일반 줄로 간단 녹음, 미터, 헤드폰·분리 모니터 출력을 처리한다. |

777줄의 기존 그래프 try-lock 실패 시에는 782줄에서 로컬 무음을 보내고 790줄에서 한 번 렌더한 상대 소리를 출력한다. 이 경로에서는 Studio 캡처·확정과 그래프 시계 전진을 건너뛴다. 두 경로는 서로 배타적이다.

## 블록과 테이크 품질

`contracts::PartnerRawBlock`에서 참가자 ID, **`handle` → `studio::PartnerRawBlock::requestId`**, 블록 자체의 epoch, 채널 수, 프레임 수, 좌우 포인터, `available`, `concealedFrames`, `silentFrames`를 옮긴다. 장치 재시작 후 달라지는 전송 번호는 Studio 핸들과 별개다. 일반 상대 뷰와 믹서 버퍼에서 암시 변환할 수 없음을 컴파일 시 검사한다.

| `PartnerTakeQuality` | 의미 |
|---|---|
| `frames` | 함께 확정한 장치 프레임 수 |
| `silentFrames` | 기존 W2 의미를 유지했다. 신원이 맞는 원음 블록이 없어 Capture가 통째로 0을 넣은 프레임이다. |
| `longestGapFrames` | 기존 W2의 최장 연속 블록 누락 길이 |
| `concealedFrames` | 수신한 원음 블록 안에서 W1b가 원음 이력으로 메운 프레임 |
| `playoutSilentFrames` | 수신한 원음 블록 안에서 W1b가 0으로 채운 프레임 |

녹음 실패로 0을 채운 전체 길이는 `silentFrames + playoutSilentFrames`다. 마이크가 보낸 정상 무음은 여기에 포함되지 않는다. `getTakeQuality`는 녹음 중과 정지 직후 모두 조회할 수 있다.

## 빌드와 시험 결과

지정된 CMake의 `local-release` 프리셋으로 `LiveMix`, `EnqueueTests`, `LiveMixCollabProbe`를 모두 빌드했다. 추가로 `local-debug`에서 `EnqueueTests`를 빌드했다. 모든 시험 실행은 `run_tests_hidden_desktop.py`를 거쳤다.

| Release 거르개 | JUCE 시험 항목 | 검사 통과 | 실패 |
|---|---:|---:|---:|
| LiveMix Collab | 244 | 41,586 | 0 |
| LiveMix Studio | 143 | 1,421 | 0 |
| LiveMix localisation | 11 | 8,243 | 0 |
| LiveMix shared | 19 | 157 | 0 |
| 합계 | 417 | 51,407 | 0 |

기존 합방 238항목·41,485검사와 W3a 신규 6항목·101검사가 합방 합계에 들어 있다. Studio에는 `Engine` 7항목, `Export` 5항목, `Controller` 6항목, `partners` 22항목을 비롯해 재생·오버더빙·장치 변경과 정지를 다루는 기존 시험이 포함된다. 아래 별도 실행은 위 합계에 다시 더하지 않았다.

| 별도 실행 | 항목 | 검사 통과 | 실패 |
|---|---:|---:|---:|
| Release · LiveMix Collab Studio raw takes | 6 | 101 | 0 |
| Release · LiveMix Collab raw playout | 15 | 340 | 0 |
| Debug · LiveMix Collab Studio raw takes | 6 | 102 | 0 |
| Debug · LiveMix Collab sources realtime | 2 | 5 | 0 |

로그는 `build/vs2022/`의 `w3a-release.log`, `w3a-full-*.log`, `w3a-focused-*.log`, `w3a-debug-final*.log`에 있다. `git diff --check`를 통과했다. 기존 파일의 CRLF와 BOM 유무를 확인했고 추가한 파일은 UTF-8, LF, BOM 없음으로 저장했다.

### LiveMix Collab Studio raw takes의 6개 항목

| 시험 | 검증 결과 |
|---|---|
| 두 엔진과 WAV 비교 | 수신기의 마이크와 상대 트랙을 함께 켰다. 승인 전과 버퍼링 중 모두 `partnerNotReady`로 막혔고 WAV가 열리지 않았다. 준비 후 시작 위치 12,345에서 5,760프레임을 썼다. 송신 플러그인이 입력을 지우고 ±0.75 파형을 냈으며 일반 미터에서 이 소리를 확인했다. 상대 WAV의 좌우 11,520개 정수 PCM24 샘플이 플러그인 전 패킷만 넣은 `CollabPlayoutW1a` 출력과 일치했다. 로컬 마이크 WAV도 같은 위치·길이로 전체 샘플이 일치했다. |
| 손실·퇴장 중 테이크 | 48kHz에서 일반 패킷을 유지한 채 원음 4개를 빼자 480프레임이 보정되고 `receiving`과 ●가 유지됐다. 40개 연속 누락에서는 추가 2,880프레임이 보정되고 나머지는 0으로 채워졌다. 테이크와 재생기의 보정·무음 수가 각각 일치했다. 퇴장 후 상대 WAV의 마지막 1,200프레임은 양쪽 모두 정확히 0이었고 마이크는 총 12,720프레임 내내 정상 입력이었다. |
| 송신 장치 재시작 | 송신 장치를 48→96kHz로 바꿨다. 같은 연결·핸들에서 전송 번호와 epoch가 바뀌었다. `recovering` 동안 녹음은 차단됐고 `receiving` 복귀 후 1,440프레임을 정확히 기록했다. 요청 중 지원 상태가 `readyToArm`에서 벗어나는 알림은 없었다. |
| 요청 취소와 방 종료 | ● 끔, `cancelPartnerRequests`, 창 닫기와 방장 퇴장에서 송신 티켓이 0으로 돌아왔다. 이전 핸들의 조회는 연결 끊김이었으며 늦은 중지가 새 요청에 영향을 주지 않았다. 재입장 시 연결 번호가 바뀌고 ●는 꺼져 있었다. |
| 웹 모노 WAV | 모의 웹 엔드포인트가 시변 마이크 신호를 PCM16으로 보냈다. 1채널 WAV의 1,440프레임이 동일한 PCM16을 재생한 기준본의 PCM24와 일치했다. 웹으로 간 새 Kind는 0개였다. |
| 앱 연결·해제와 세 번째 참가자 | 주 창이 레코딩 창을 나중에 생성해도 상대가 나타났다. 세션을 분리하고 다시 붙인 뒤 요청이 살아 있는 주 창을 해제해도 송신이 멎었다. 세 번째 참가자는 일반 패킷을 받았으나 해당 상대의 원음 전달 0건, 원음 입력 블록 없음이었다. |

Debug에서는 첫 테이크의 실제 수신 `MixEngine::renderBlock` 48회를 다른 스레드가 `CollabAudio` 수명 잠금을 잡은 상태로 실행했다. CRT 훅에서 콜백 스레드의 할당·재할당·해제는 모두 0회였다. 기존 W1b의 1,600회 콜백 시험도 통과했다. 그래프의 기존 비차단 try-lock은 유지했다. 새 호출 경로에 기다리는 잠금을 추가하지 않았으며, CRT 훅이 모든 OS 잠금이나 외부 플러그인의 동작을 계측하는 것은 아니다.

## 구현 선택과 검증 범위

- W2 상태 이름, ● 가능 조건, 준비 전 epoch 0 처리와 기존 품질 필드의 의미를 유지했다. 알림에는 메시지 스레드 타이머를 선택했고 요청 중에는 진행 상태와 지원 표시를 분리했다. 새 화면 문구는 추가하지 않았다.
- 초기 시험의 3인자 `pushLocal` 호출은 정상 무음 원음 패킷을 만들었다. 실제 누락을 재현하도록 원음 티켓을 비운 4인자 호출로 바꿨다. 원음 미터는 준비 알림으로 입력이 게시된 다음 블록부터 확인했다.
- 100ms 손실 뒤 무음의 방 시계 기준은 1,920프레임이다. 여러 패킷씩 공급한 시험에서 공통 드리프트 보정으로 장치 출력은 1,921프레임이 되기도 했다. 방 시계 대비 1프레임 이내와 재생기·테이크 사이의 정확한 수 일치를 함께 검사한다. WAV 샘플 비교에는 허용 오차를 두지 않았다.
- 네이티브는 실제 루프백 UDP와 두 개 이상의 엔진·세션을 사용했다. 방 서버와 웹 엔드포인트는 모의 구현이며 오디오 콜백은 시험에서 구동했다. 실제 인터넷·브라우저·ASIO 장치·외부 VST 조합은 이 시험의 범위 밖이다.

## W3b에 넘길 내용

1. `LiveMixCollabProbe`는 빌드했다. Probe에 상대 트랙 녹음과 실물 실행 절차를 추가하는 작업은 W3b에 남아 있다. `CollabPartnerDirectory`의 수명은 세션 안쪽, Studio 컨트롤러 바깥쪽으로 둔다.
2. 실물 실행기에서는 양쪽의 실제 장치 레이트와 방 레이트, 참가자 번호, 연결 번호, Studio 핸들, 소스 epoch 및 현재 전송 번호를 구분해 기록하면 재시작 구간을 확인할 수 있다. 실제 ●와 녹음 준비는 `receiving`으로 판정한다.
3. 상대 WAV와 로컬 WAV의 시작 위치·길이, 일반 줄의 효과음과 상대 원음의 분리, 웹 모노, 손실 후 복귀, 퇴장 뒤 무음, 저장 질문을 띄운 동안의 송신 종료를 확인한다. 품질은 정지 후 `getTakeQuality`에서 트랙별로 수집한다. 품질 값을 세션 파일에 영구 보존하는 변경은 하지 않았다.

## 커밋 메시지 초안

```text
LiveMix 합방 상대 원음을 레코딩 창의 같은 테이크에 기록 (W3a)

- 합방 세션과 Studio 상대 목록의 지원·요청·복구 상태 및 수명 연결
- 한 번 렌더한 원음으로 마이크와 상대 트랙을 함께 확정
- 원음 보정·무음과 입력 블록 누락을 테이크별로 분리 집계
- UDP 루프백, PCM24 WAV 비교, 웹 모노와 실시간 콜백 검증
```
