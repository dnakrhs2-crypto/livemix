# LiveMix 합방 녹음용 원음 수신 검증 W1b

2026-12-16 · 기준 커밋 `1e4cacd8` · 작업 폴더 `gocue-lmpartner`

## 결과와 범위

참가자별 일반 줄과 녹음용 원음이 한 번의 `renderSources`에서 같은 장치 시점으로 나온다. 네이티브의 일반 패킷은 원음 입력으로 쓰지 않는다. 웹은 로컬 요청이 켜진 참가자의 검증된 모노 PCM16을 사용한다. Studio 입력과 테이크 파일 연결은 W3에 남겼다.

방 서버, HTTP 능력, v1·v2 패킷 규약, 웹 클라이언트와 웹 전송, Studio, 화면, W1a 송신부는 그대로다. 기존 헤드폰·OBS·간단 녹음·미터는 일반 줄만 읽는다. 커밋·판올림·배포는 하지 않았다.

## 코드 변경

| 파일 | 함수와 역할 |
|---|---|
| `livemix/src/CollabContracts.h` | `PartnerRawBlock`, `RenderedSources::raw`를 추가했다. 일반 상대 뷰와 별개의 자료형이다. |
| `livemix/src/CollabRawPlayout.h/.cpp` | 새 클래스의 `prepare`, `approve`, `push`가 슬롯을 준비하고 수신한다. `begin`, `load`, `refill`, `render`, `missing`, `finishChunk`, `finish`가 원음 이력·PLC·출력을 처리한다. `stats`, `readPeak`가 준비 상태, 누계, 피크를 제공한다. |
| `livemix/src/CollabPlayout.h/.cpp` | `prepare`, `pull`, `loadPacket`, `beginRefill`, `resetPlayback`에서 두 줄의 입력 위치와 ASRC 처리를 묶었다. `startPlayback`, 지터 추정, 드리프트 조절식은 유지했다. |
| `livemix/shared/lm_asrc.h/.c` | `lm_asrc_clear_channels`로 지정 채널부터 FIR 이력만 지운다. 기존 필터 계수와 처리 루프는 그대로다. |
| `livemix/src/CollabPlc.h/.cpp` | `conceal`이 예측·감쇠로 메운 길이를 돌려준다. 기존 파형 계산은 유지했다. |
| `livemix/src/CollabAudio.h/.cpp` | `prepare`, `applyRoster`, `setPartnerRaw`, `publishSlots`로 요청별 수명과 버퍼를 관리한다. `setRawApprovals`, `receiveRaw`, `receiveV2`가 네이티브와 웹 입력을 구분한다. `renderSources`, `getRawPlayback`, `readRawPeak`, `transportStopped`에 출력·조회·종료 처리를 연결했다. |
| `livemix/src/CollabTransport.cpp` | `starTick`이 유효한 승인 상태를 원음 수신 큐 처리 전에 전달하고 `stopStar`가 승인을 해제한다. |
| `livemix/src/CollabSession.h/.cpp` | `startTransport`에서 `onRawAudio`를 연결했다. `requestPartnerRaw`, `stopPartnerRaw`, `applyRoster`, `getPartnerRawState`가 Studio 핸들과 현재 epoch의 재생 상태를 묶는다. |
| `livemix/src/MixEngine.cpp` | `finishOutput`의 기존 호출 한 곳에서 `sources.raw`를 꺼낼 수 있다. 연결 위치를 주석으로 표시했다. Studio 호출 순서와 믹서 경로는 유지했다. |
| `CMakeLists.txt`, `tests/CMakeLists.txt` | 원음 재생기, 새 시험과 기준 재생기를 등록하고 ASRC 할당 검사본의 함수 이름을 분리했다. |
| `tests/LiveMixCollabRawPlayoutTests.cpp`, `tests/reference/CollabPlayoutW1a.h/.cpp` | 장치 시계, 비트 비교, 원음 격리, 복구, 웹과 요청 수명 시험을 추가했다. |
| `tests/LiveMixCollabSessionTests.cpp`, `tests/LiveMixCollabSourcesTests.cpp` | 실제 세션·루프백 경유, 모의 웹 엔드포인트, 장치 재시작과 Debug CRT 계측에 원음을 포함했다. |

## 수신과 재생 시계

- 전송 스레드는 W1a의 승인·목적지·중복 검사를 통과한 네이티브 원음만 콜백에 전달한다. 로컬 키가 첫 칸이고 두 번째 칸은 비어 있다. 세션 세대, 방 번호, 명단 revision, 로컬 요청자, 소스 ID·종류·epoch, Studio 핸들에 연결된 현재 전송 번호, Kind와 형식을 확인한다. 콜백 안에서 PCM24를 디코딩해 복사한다.
- 웹은 로컬 요청 핸들이 세대 번호다. `receiveV2`에서 일반 웹 패킷을 검증한 뒤 그 참가자의 원음 슬롯에도 모노 PCM16을 넣는다. 웹으로 새 패킷을 보내지 않는다.
- 두 슬롯의 인덱스는 `(firstFrame / 120) % 1024`다. 원음 슬롯은 CAS로 소유권을 얻고 프레임·epoch·요청 세대를 확인한다. 일반 줄의 `readyFrames`, `publishedEpoch`, 도착 분포, 손실 창은 원음 입력이 바꾸지 않는다.
- v2는 참가자마다 4채널 ASRC 하나를 쓴다. 일반 L/R과 원음 L/R을 한 번에 처리하므로 `skipAtStart`, `packetPosition`, 비율, 위상, 소비량과 생성량이 같다. 비활성 원음 입력은 0이다. 요청이 바뀌면 미완성 패킷의 원음 두 채널과 해당 FIR 이력만 지운다. v1은 2채널이다.
- 일반 패킷이 빠져도 공통 시계가 다음 프레임을 선택하면 그 위치의 유효한 원음은 쓴다. 공통 시계가 멎으면 원음도 독립적으로 진행하지 않는다. 원음 전용 `CollabPlc`가 장치 레이트에서 원음 이력만으로 보정하고 복귀 때 크로스페이드한다. 주기가 잡히면 최대 60ms, 주기를 찾지 못하면 기본 2.5ms 감쇠 후 0이다. 수동 재버퍼·목표 변경에는 원음 자체의 마지막 출력으로 최대 5ms 감쇠하고 대기 중에는 0을 쓴다.
- 요청 시작·정지 때 메시지 스레드에서 새 슬롯 표를 게시한다. 일반 재생기는 유지한다. 상대가 바뀌면 새 재생기를 쓰며 epoch만 바뀌면 같은 핸들의 통계만 이어받는다. PCM·필터·PLC·피크는 넘기지 않는다. 장치 버퍼와 슬롯, 필터, PLC 저장소의 할당·해제는 실시간 콜백 밖에서 한다.

## Studio가 읽을 상태

`getPartnerRawState(participantId, handle)`은 W1a의 `status`, `reason`, `sourceEpoch`, `handle`, `requestId`에 `playout`을 더한다. 녹음 가능 판단에는 **`playout.playback == RawPlayback::receiving`** 을 사용한다.

| 상태 | 전이 조건 |
|---|---|
| `inactive` | 승인 전이나 거절·만료·중지·교체·퇴장 상태다. 요청 중, 구판, 응답 없음 등은 기존 `status`와 `reason`으로 구분한다. |
| `buffering` | 네이티브 승인 또는 웹 로컬 요청 직후다. 아직 현재 요청의 정상 출력이 충분하지 않다. |
| `receiving` | 재생 중이고 현재 epoch의 실수신 원음으로만 만든 온전한 장치 콜백이 **연속 2개 이상, 합계 20ms 이상**이다. 보정·0 채움·복구 겹침은 준비 구간에서 제외한다. 마이크가 정상적으로 보낸 0은 실제 입력으로 인정한다. |
| `recovering` | 요청을 유지한 채 상대 epoch가 바뀌었다. 네이티브는 새 전송 번호로 다시 승인받고 같은 준비 조건을 충족하면 `receiving`으로 돌아간다. |

한 번 준비된 유효 요청은 같은 epoch의 손실과 재충전 중에도 `receiving`을 유지한다. 긴 손실에서는 원음 출력이 0이 되고 통계가 늘어난다. 녹음 중 트랙이 영구히 빠지는 것을 방지하기 위한 선택이다. 요청이 만료되거나 소스가 나가면 수신 중으로 보고하지 않는다.

| `playout` 필드 | 단위와 집계 |
|---|---|
| `realFrames` | 실제 원음 패킷을 재생한 장치 프레임. 마이크 자체의 무음과 복귀 겹침의 실제 입력 구간을 포함한다. |
| `missingFrames` | `concealedFrames + silentFrames`. 공통 시계가 해당 요청의 첫 프레임을 선택하기 전 대기는 누계에서 제외한다. |
| `concealedFrames`, `silentFrames` | 원음 이력으로 메운 구간과 0으로 채운 구간의 장치 프레임 수다. 정상 마이크 무음은 포함하지 않는다. |
| `missingPackets`, `latePackets` | 선택한 120프레임 위치에서 유효한 원음 슬롯이 없었던 횟수와 원음 재생 위치를 지나서 도착한 패킷 수다. 전송 계층에서 이미 거른 패킷은 제외한다. |
| `lossPercent` | 누적 `100 × missingFrames / (realFrames + missingFrames)`다. 분모가 0이면 0이다. |
| `longestGapMs`, `epochChanges` | 장치 레이트로 환산한 최장 연속 손실 시간과 같은 Studio 핸들 안에서 소스 epoch를 교체한 횟수다. |

누계는 요청 단위다. 같은 사람·핸들의 epoch 변경 때는 이어지고 새 요청 때 초기화된다. `getPartnerRawState`와 `getStudioPeers`는 피크를 소모하지 않는다. `CollabAudio::readRawPeak(id, handle)`은 원음 전용 최대 절댓값을 읽고 해당 값만 비운다.

## 출력 블록과 W3 인계

`contracts::RenderedSources::raw[0..1]`의 자료형은 `contracts::PartnerRawBlock`이다. 일반 `AudioSourceView`에서 생성·암시 변환할 수 없음을 컴파일 시 검사한다. 포인터의 유효 기간은 다음 `renderSources` 또는 장치 `prepare` 전까지다.

| 필드 | W3 처리 |
|---|---|
| `participantId`, `handle`, `streamEpoch` | 해당 블록을 만든 참가자·Studio 핸들·epoch다. W2의 `studio::PartnerRawBlock::requestId`에는 **`handle`** 을 넣는다. 네트워크 `requestId`는 재승인 때 달라진다. |
| `channels`, `frames`, `left`, `right` | 장치 레이트의 평면 float PCM이다. 네이티브는 2채널이고 웹은 1채널로 좌우가 같은 주소다. |
| `available` | 현재 세대의 실제 원음 출력이 시작된 재생기가 만든 블록임을 표시한다. 이후 손실 보정과 무음 구간도 포함한다. 녹음 준비 판정은 별도다. |
| `concealedFrames`, `silentFrames`, `peak` | 해당 블록에서 보정한 수, 0 채움 수, 좌우 최대 절댓값이다. 블록의 0 채움 수에는 첫 재생 전 대기도 포함된다. |

1. W3에서 `studio::PartnerDirectory`를 연결하고 지원·요청·준비 상태를 매핑한다. `sourceEpoch`를 W2의 `streamEpoch`로 전달한다. 상태 조회와 변경 알림을 연결할 때 일반 미터를 소모하는 `getSnapshot` 호출을 추가할 필요가 없다.
2. `MixEngine::finishOutput`에서 한 번 받은 `sources.raw`를 같은 장치 블록의 `capturePartnerRaw`에 넘기고 `commitChunk`와의 순서를 맞춘다. 참가자·핸들·epoch·채널·프레임을 확인하고 입력이 없으면 무음으로 처리한다. 일반 줄로 대체하지 않는다.
3. W2의 블록에는 보정·0 채움 수가 없다. 실제 테이크 품질에 재생기 내부의 무음까지 반영하려면 이 두 수를 W3에서 전달하고 테이크별로 보관해야 한다. 상대별 요청 누계와 테이크별 통계를 구분한다.

## 빌드·시험 결과

지정된 CMake `local-release` 프리셋과 MSBuild `-m -v:m -nologo`로 `LiveMix`, `EnqueueTests`, `LiveMixCollabProbe`를 모두 빌드했다. Debug의 `EnqueueTests`도 빌드했다. 기존 이름 가림과 JUCE 사용 중단 경고가 남아 있다. 시험 실행에는 모두 `run_tests_hidden_desktop.py`를 썼다.

| 시험 이름 | JUCE 시험 항목 | 통과한 검사 | 실패 |
|---|---:|---:|---:|
| LiveMix Collab | 238 | 41,485 | 0 |
| LiveMix Studio | 120 | 1,183 | 0 |
| LiveMix localisation | 11 | 8,181 | 0 |
| LiveMix shared ASRC and protocol | 19 | 157 | 0 |
| LiveMix Collab raw playout | 15 | 340 | 0 |
| LiveMix Collab R8 session integration | 9 | 212 | 0 |
| LiveMix Collab sources realtime callbacks, Debug | 2 | 5 | 0 |

W1a의 기존 합방 223항목·41,114검사에 새 재생 시험 15항목·340검사와 기존 항목 안의 추가 검사 31개가 더해졌다. 원음 재생과 R8 세션 행은 합방 전체에 포함된 시험을 별도로 실행한 결과다. Debug 행은 별도 실행이다. 최종 로그는 `build/vs2022/w1b-full-*.log`, `w1b-release-r8next.log`, `w1b-rt-debug.log`, `w1b-extra-*.log`에 있다.

### 비트 동일성·시점·격리 검증

| 시험 | 확인한 결과 |
|---|---|
| W1a 기준본 | `git show 1e4cacd8`의 두 재생기 파일과 기준본을 비교했다. 출처 한 줄과 클래스·include 이름을 정규화하면 양쪽 모두 일치한다. 기준본은 2채널 경로를 실행한다. 기존 PLC와 ASRC의 파형 계산 코드를 공유한다. |
| 일반 출력과 제어값 | 같은 패킷·도착 시간·콜백을 주고 매 블록 좌우 float의 모든 바이트를 `memcmp`했다. 상태·목표·채움·ppm·10초 손실률·수신·누락·지연·언더런도 일치했다. 원음 미요청, 요청 반복, 원음 손실, 일반 손실, 동시 손실, 재버퍼를 포함한다. |
| 레이트와 콜백 | 방 44.1/48kHz × 장치 44.1/48/96kHz의 각 조합에서 32·64·120·128·256·512·1024·2048, 17·119·121·257 및 준비 크기 120을 넘는 가변 호출을 검사했다. 각 조합에 0·±100·±500·±1000ppm을 분산했다. 같은 PCM을 넣었을 때 두 출력은 샘플 위치 차이 0프레임이었다. |
| 장시간 | 44.1→48kHz, 257프레임에서 +1000ppm 5분과 −1000ppm 30분을 모의 재생했다. 모든 블록의 두 출력이 일치했다. 기존 1시간 모의 시계 시험 12개도 통과했다. |
| 플러그인 차단 | 일반에 1,721Hz 톤, 원음 왼쪽에 283Hz 톤과 오른쪽에 0을 넣었다. 96kHz 출력 720블록 × 257프레임의 좌우를 PCM24로 다시 변환해 원음 패킷만 받은 기준본과 전부 비교했다. 콜백 종료 직후 깨뜨린 입력 버퍼도 출력에 영향을 주지 않았다. |
| 손실과 복구 | 일반만·원음만·둘 다 1·2·4·20·100패킷씩 빠뜨렸다. 일반 톤이 다른 두 재생기의 원음이 복구까지 같았다. 48kHz의 200Hz 원음에서 긴 손실은 최대 2,880프레임을 보정하고 이후 정확히 0이었다. 역순·중복·12패킷 지연 급증과 수동 재버퍼도 확인했다. |
| 수명과 준비 | 승인만 받은 경우, 잘못된 키·epoch·세션·상대·종류, 승인 철회, 정상 무음, 패킷 중간 재요청, 자리 재사용을 검사했다. 루프백 3인 방의 요청자에게만 원음이 전달됐다. 44.1kHz 방에서 송신 장치를 96kHz로 재시작하자 같은 핸들에 새 전송 번호가 배정됐고 복구 뒤 무음 마이크로 수신 중이 됐다. |
| 웹 | 방장이 경유한 웹 모노 PCM16의 원음과 일반 출력이 기준본과 일치했다. 모의 웹 엔드포인트에서 새 Kind를 센 결과는 0개였다. |
| 실시간 경로 | Debug CRT 훅으로 네이티브 원음·주기적 손실·웹 탭·두 줄 렌더·모니터·송신 입력을 포함한 1,600회 콜백의 할당·재할당·해제 0회를 확인했다. 다른 스레드가 수명 잠금을 보유한 동안 완료됐다. 새 잠금이 없는지 코드도 검토했다. 전체 플러그인 체인과 실제 장치 드라이버를 계측한 수치는 아니다. |

초기 시험에서 수동 재버퍼가 역순 패킷 181을 비워 예상보다 한 패킷이 더 빠졌다. 재버퍼 직전 12개와 이후 기준본에도 생긴 1개를 나눠 검사했다. 세션 시험은 32개를 한꺼번에 보내면 일반 재생기의 시작 목표만큼만 남아 준비 시간에 못 미쳤다. 4개씩 공급하며 같은 양을 재생하도록 바꿨다. 장치 재시작 시험은 명단에 이름이 보일 때보다 연결·지원 확인이 늦어, 지원 확인 후 요청하는 순서로 맞췄다.

## 설계와 달라진 점 및 검증 범위

- 설계 4.3의 한 패킷 감쇠 권고는 W1b 확정안에 따라 원음 전용 PLC로 바꿨다. 웹은 별도 협상 없이 검증된 일반 웹 줄을 로컬에서 탭한다.
- 지시문에서 예시로 든 연속 2블록과 20ms를 둘 다 적용했다. W1a의 네트워크 상태를 보존하기 위해 준비 상태와 손실 집계는 `playout`에 함께 뒀다.
- 시계 오차와 버퍼 크기는 각 레이트 조합에서 분산해 검사했다. 손실 종류·길이는 48kHz에서 모두 교차했다. 모든 시험 축의 전수 조합이나 실제 인터넷·브라우저·장치 간 녹음은 실행하지 않았다.
- W1b의 경계는 장치 레이트 원음 블록까지다. W3의 Studio 어댑터, 녹음 파일, 화면 연결은 이 결과에 포함되지 않는다.

## 커밋 메시지 초안

```text
LiveMix 합방 원음을 상대별 공통 재생 시계로 수신하고 녹음 블록 제공 (W1b)

- 네이티브 요청별 PCM24 슬롯과 로컬 웹 PCM16 탭 연결
- 4채널 ASRC로 시점 공유, 원음 전용 PLC와 손실 통계 분리
- Studio 준비·복구 상태 및 참가자·핸들·epoch가 있는 원음 블록 제공
- W1a 비트 비교, 장시간 드리프트, 손실·재시작·경유·실시간 시험 추가
```
