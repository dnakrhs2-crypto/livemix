# LiveMix 합방 상대 원음 송신 W1a 검증 보고서

기준은 `livemix-partner-raw`의 `84fe7317`이다. W1a는 네이티브 지원 조회, 요청 수명, 방장 경유, 마이크 합산, 송신, 수신 검증과 집계까지 포함한다. 실제 레코딩 창의 상대 트랙과 WAV 작성은 후속 작업에 남아 있다.

## 변경한 코드

경로에서 별도 표기가 없는 파일은 `livemix/src/` 아래에 있다.

| 파일 | 바꾼 부분 |
|---|---|
| `CollabContracts.h`, `CollabProtocol.h/.cpp` | `Kind`, `RawControl`, `RawKeys`, `RawAudioView`, `validHeaderV2`, `read/writePacketV2`, `read/writeRawControl`, `read/writeRawAudio`에서 새 형식을 구별하고 검사한다. |
| `CollabRawControl.h/.cpp` 신규 | `install`, `acknowledge`, `receive`, `request`, `stop`, `tick`, `outgoing`, `authorized`, `acceptFrame`, `disconnect`, `close`가 요청자·주인·방장 상태를 관리한다. 시간은 호출자가 단조 시계의 밀리초 값을 넘긴다. |
| `CollabTransport.h/.cpp` | `receiveLoop`, `receiveV2`, `receiveRaw`, `sendLocal`, `queueRaw`, `flushRaw`, `starTick`에서 네이티브 전용 검증·경유·전송을 맡는다. `notifyRoster`, `installHostRoster`, `setPeers`, `leaveLink`, `stopStar`, `stop`이 연결 수명을 반영한다. |
| `MixEngine.h/.cpp` | `prepare`에서 `partnerRawSend`를 미리 할당한다. `renderBlock` 입구에서 활성 요청 세대를 한 번 읽고, 모든 청크에서 마이크 입력에 기존 `start`·`end`를 적용해 합산한다. 그래프 잠금 실패 시 두 입력 모두 무음이다. |
| `CollabAudio.h/.cpp`, `CollabSender.h/.cpp` | `pushLocal`, `push`, `setRawRequests`, `drainPaired`, `prepare`, `resetSession`이 두 줄을 동일한 FIFO 예약·읽기 위치·패킷 경계로 처리한다. |
| `livemix/shared/lm_asrc.h/.c` | `lm_asrc_align_clock_and_clear_history`가 위상·입력 대기량·비율만 옮기고 원음 이력을 0으로 만든다. FIR 길이는 변환기에서 얻는다. |
| `CollabSession.h/.cpp` | `getStudioPeers`, `requestPartnerRaw`, `stopPartnerRaw`, `getPartnerRawState`와 `applyRoster`, `leave`의 요청 정리를 추가했다. `getSnapshot`과 미터를 사용하지 않는다. |
| `CMakeLists.txt`, `tests/CMakeLists.txt` | 상태 기계와 새 시험 3개를 등록하고, 기존 ASRC 할당 검사판의 함수 이름을 분리했다. |

## 전송 규약

모든 다중 바이트 필드는 리틀 엔디언이다. 오프셋은 각 표의 시작 위치를 기준으로 한다. v1과 기존 v2의 offer·roster·오디오 코덱, HTTP 능력 다섯 개와 `allCapabilities=0x1f`는 유지했다.

### 48바이트 v2 헤더

| 바이트 | 형식 | Kind 14 `rawControl` | Kind 15 `rawAudio` |
|---|---|---|---|
| 0–3, 4, 5 | u32, u8, u8 | 기존 magic, 2, 14 | 기존 magic, 2, 15 |
| 6–7 | u16 flags | 0 | 1, stereoPcm24 |
| 8–15 | u64 session | 현재 방 | 현재 방 |
| 16–19 | u32 origin | 현재 링크 송신자 | 마이크 주인 |
| 20–23 | u32 seq | 송신 시 0 | 같은 일반 패킷의 seq |
| 24–31 | u64 firstFrame | 0 | 같은 일반 패킷의 firstFrame |
| 32–33, 34–35 | u16, u16 | 0, 32 | 120, 744 |
| 36–39 | u32 linkSender | 현재 링크 송신자 | 현재 링크 송신자 |
| 40–43 | u32 streamEpoch | 0 | 같은 일반 패킷의 0이 아닌 epoch |
| 44–47 | u32 rosterRevision | 현재 ACK가 끝난 명단 | 현재 ACK가 끝난 명단 |
| 합계 | 헤더와 본문 | **80바이트** | **792바이트** |

원음은 `firstFrame % 120 == 0`과 `seq == uint32_t(firstFrame / 120)`을 모두 검사한다. 일반 스테레오 768바이트·웹 모노 288바이트와 길이가 다르다. Kind만 바꾼 패킷은 양방향 모두 거절한다.

### 제어 본문 32바이트

| 바이트 | 형식 | 필드와 규칙 |
|---|---|---|
| 0 | u8 | 원음 규약 버전 1 |
| 1 | u8 | query 1, supports 2, start 3, started 4, renew 5, renewed 6, stop 7, stopped 8, rejected 9 |
| 2 | u8 | supports에서 rawSend 1, rawReceive 2, rawRelay 4를 조합한다. 다른 명령에서는 0이다. |
| 3 | u8 | rejected에서 unsupported 1, relayUnavailable 2, ended 3, expired 4 중 하나를 보낸다. 나머지는 0이다. |
| 4–7, 8–11 | u32, u32 | requesterId와 sourceId는 서로 다른 참가자 ID이며 0을 허용하지 않는다. |
| 12–15 | u32 | sourceEpoch는 원음 주인의 현재 epoch다. |
| 16–23 | u64 | requestId는 query와 supports에서만 0이다. |
| 24–27 | u32 | renewalSeq는 renew와 renewed에서만 양수다. |
| 28–31 | u32 | connectionGeneration은 현재 링크의 손님 예약 세대다. 경유할 때 다음 링크 값으로 바꾼다. |

### 오디오 본문 744바이트

| 바이트 | 형식 | 내용 |
|---|---|---|
| 0–3, 4–11 | u32, u64 | 첫 requesterId와 requestId |
| 12–15, 16–23 | u32, u64 | 두 번째 requesterId와 requestId. 빈 칸은 12바이트 전부 0이다. |
| 24–743 | 120 × 2 × 3 | 프레임마다 왼쪽·오른쪽 순서의 PCM24 |

요청자 ID는 오름차순이고 한 사람이 두 칸을 차지할 수 없다. 서로 다른 요청자는 각자 발급한 번호가 같아도 된다. 원음 주인은 자기 원음을 요청할 수 없다. 손님은 두 요청을 한 번에 올리고 방장은 각 수신자에게 그 사람의 키만 남긴다.

## 상태와 수명

| 위치·사건 | 처리와 다음 상태 |
|---|---|
| v2 연결과 명단 ACK | 네이티브별로 `checking`에서 조회한다. 200ms 간격으로 최대 5회 보낸다. 지원이 확인되면 `available`이다. |
| 무응답·미지원 | `noResponse`로 조회를 끝낸다. 명단·epoch 변경이나 새 Studio 요청 때 재조회한다. v1 또는 명시적 송신 미지원은 `legacy`, 방장이 명시적으로 경유를 지원하지 않으면 손님끼리 `hostLegacy`다. 판 번호를 사용하지 않는다. |
| 웹 참가자 | `web`은 기존 웹 줄을 쓸 수 있다는 표시다. 새 제어와 오디오를 웹 링크로 보내지 않는다. |
| 요청자 시작 | 새 번호를 예약하고 `requesting`에 둔다. 지원 경로에 start를 보내고 200ms 간격으로 재시도한다. started가 일치하면 `approved`다. 응답이 없으면 시작 대기 한도는 3초다. |
| 원음 주인·방장 시작 | 원음 주인은 시작을 승인하고, 방장은 실제 주인의 started 이후에만 경유를 허용한다. 같은 start에는 다시 응답하되 만료 시각을 옮기지 않는다. |
| 유지 | 요청자가 500ms마다 renew를 보낸다. ACK 유실 시 같은 순번을 200ms 간격으로 재시도한다. 주인과 방장은 증가한 순번으로만 각각 2초를 연장한다. 오디오와 중복 응답에는 연장 효과가 없다. |
| 해제·거절·만료 | 로컬 허가를 해제하고 stop을 최대 2초간 재전송한다. stop이 먼저 와도 종료 번호를 기억한다. 과거 stop은 새 요청에 영향을 주지 않는다. 거절은 `rejected`와 사유, 시간 초과는 `noResponse`로 조회한다. |
| 명단·epoch 변경 | 이전 명단의 대기 패킷을 폐기하고 링크별 ACK를 다시 기다린다. 같은 참가자의 원음 epoch가 바뀌면 Studio 핸들을 유지하고 새 전송 번호로 재협상한다. |
| 퇴장·방 종료 | 해당 경로를 해제한다. 방장이 나가면 손님 경유도 끝난다. 세션이 사라진 요청은 `left`다. 닉네임이나 OBS 자리로 요청을 이어받지 않는다. |

방장은 각 요청의 실제 링크·주소와 세션, 서로 다른 명단 참가자, 양쪽 링크 ACK, 기능과 epoch, 승인된 요청 번호를 검사한다. 송신 큐에 넣을 때와 보내기 직전에 다시 검사한다. 두 요청 중 하나만 만료되면 남은 키로 전송한다. 방장 자신의 활성 요청이 없으면 로컬 원음 싱크를 호출하지 않는다.

## 구현에서 정한 세부 사항과 설계 차이

- 확정 지시대로 웹은 기존 웹 줄을 쓰는 상태만 노출한다. 화면·사이트·웹 클라이언트·방 서버·Studio·수신 재생기·PLC를 수정하지 않았다.
- 지원 조회, 거절 사유, 기능 비트의 숫자는 위 표대로 정했다. Studio가 받은 핸들은 일반적으로 전송 번호와 같다. 장치 재시작 후에도 처음 받은 핸들로 취소할 수 있도록 현재 전송 번호를 별도로 둔다.
- 원음 수신은 전용 64개 큐를 사용한다. 포화 시 새로 들어온 패킷을 버려 생산자가 소비 중인 슬롯을 덮지 않는다. 송신은 링크별 64개로 가장 오래된 원음을 버린다. 기존 UDP 128개와 일반 송신 64개는 그대로다. 최근 64패킷은 요청별로 역순 도착을 허용하며 중복과 그보다 오래된 패킷을 거른다.
- 새 요청이 시작된 시점을 FIFO 입력에 기록한다. 경계를 걸친 패킷과 새 요청에 이전 FIR 입력이 남을 수 있는 구간을 제외한다. 구독자가 추가돼도 기존 구독자의 원음 이력과 일반 줄의 시계는 유지한다. PCM24 포화는 기존 `packPcm24`와 같으며 별도 클리핑 계수는 추가하지 않았다.
- 방장은 경유할 원음 바이트를 수신한다. 이 작업의 접근 제한은 링크와 로컬 싱크의 목적지 검사다. 별도의 종단 간 암호화는 포함하지 않는다.

## 검증

지정된 CMake로 `local-release`의 **LiveMix, EnqueueTests, LiveMixCollabProbe**를 모두 빌드했다. 첫 병렬 시도에서는 기존 중간 파일에 대한 MSB3491 접근 오류가 났다. 같은 프리셋에 MSBuild 옵션 `-m:1 -nr:false -v:m -nologo`를 전달해 해결했다. 모든 시험은 `run_tests_hidden_desktop.py`로 실행했다.

| 최종 거르개 | 시험 항목 수 | 통과한 검사 수 | 실패 |
|---|---:|---:|---:|
| LiveMix Collab | 223 | 41,114 | 0 |
| LiveMix Studio | 120 | 1,183 | 0 |
| LiveMix localisation | 11 | 8,181 | 0 |
| LiveMix Collab raw protocol | 3 | 73 | 0 |
| LiveMix Collab raw subscriptions | 8 | 60 | 0 |
| LiveMix Collab raw sender | 13 | 166 | 0 |
| LiveMix Collab sources realtime callbacks, Debug | 2 | 5 | 0 |

시험 항목은 JUCE `beginTest`, 검사는 실행기 합계다. 원음 전용 299건은 합방 합계에 포함된다. 합방은 기존 195항목, 신규 전용 24항목, 추가 UDP 4항목으로 구성된다. 기존 항목 내부에도 검사를 추가했다.

변경 전 실행 파일에서는 합방 40,693건 통과·26건 실패, Studio 1,183건 통과였다. 실패가 발생한 `LiveMix Collab Session`과 `LiveMix Collab punch start`는 같은 변경 전 실행 파일로 각각 다시 실행했을 때 417건과 78건이 모두 통과했다. 첫 실행에서만 실패한 원인은 확정하지 않았다. 최종 합방 전체 실행에서 기존 195항목도 전부 통과했다.

| 검증 대상 | 시험 파일과 결과 |
|---|---|
| 설계 9.2의 1–5 | `LiveMixCollabRawProtocolTests.cpp`가 LE 고정 바이트, 명령별 필드, 길이·flags·ID 오류, Kind 교환 거절과 기존 offer·능력 값을 검사한다. 기존 protocol·roster·room v2 시험도 통과했다. |
| 6–7, 11, 13–14 | `LiveMixCollabV2Tests.cpp`에서 새 Kind를 무시하는 구판, ACK 전 차단, 잘못된 주소·세션·세대·epoch·revision·요청 번호, 중복, 중지 후 패킷을 검사했다. B만 C를 요청할 때 방장 A의 싱크는 0개다. A도 합류한 구간에서 C가 8개를 보내 두 수신자가 각 8개를 받았다. 웹 링크에 새 Kind가 도착하지 않았다. |
| 8–12 | `LiveMixCollabRawSubscriptionTests.cpp`가 가짜 시계로 제어 유실·중복·역순·거절, 중지 선착, 번호 변경, 2초 만료, 장치 재시작과 세 사람의 여섯 요청을 검사했다. 마지막 갱신 1,999ms 뒤에는 유효하고 2,000ms에 방장과 주인 양쪽에서 만료됐다. |
| 송신 시계·기존 줄 | `LiveMixCollabRawSenderTests.cpp`에서 장치 44.1·48·96kHz × 방 44.1·48kHz × 32·64·120·128·256·512·1024·2048·17·119·121·257프레임으로 검사했다. 기존 스테레오 ASRC로 입력 전체를 한 번에 변환한 기준과 활성·비활성 양쪽의 일반 패킷 바이트·수·순서가 일치했다. UDP에서도 최종 헤더와 좌우를 바꾼 시험 신호의 PCM24를 대조했다. |
| 플러그인 차단 | 같은 파일에서 입력을 덮는 채널 967Hz·마스터 1481Hz 플러그인과 Studio 재생을 켰다. 모노와 마스터 제외 스테레오 입력, ON·채널 뮤트·전체 뮤트, 일반 송신 선택 전환, 재생 종료 뒤 창이 닫힌 상태를 포함해 36패킷의 PCM24가 마이크와 램프만 사용한 기준과 일치했다. 입력이 0인 구간도 전부 0이었다. |
| 혼잡·콜백 | `LiveMixCollabV2Tests.cpp`에서 한 번에 66개를 넣었을 때 두 큐가 각각 앞의 2개를 버렸다. `LiveMixCollabEngineTests.cpp`에서 잠금 실패 시 원음 10패킷이 모두 무음이었다. `LiveMixCollabSourcesTests.cpp`의 Debug CRT 계측은 수명 잠금을 다른 스레드에서 잡은 채 수신·렌더·모니터·두 줄 입력 1,600회 동안 할당·재할당·해제 0회를 확인했다. 전체 플러그인 체인을 계측한 수치는 아니다. |
| Studio API | `LiveMixCollabSessionTests.cpp`에서 원문 닉네임, 기존 미터 보존, 네이티브 요청·취소·재요청·퇴장, v1과 웹 줄 상태를 검사했다. |

최종 빌드·실행 로그는 작업 폴더의 `build/vs2022/w1a-final*.log`에 있다.

## W1b 연결 지점

1. 메시지 스레드에서 `getStudioPeers()`로 ID·epoch·닉네임 원문·종류·연결 상태·지원 상태를 읽는다. `requestPartnerRaw(id)`가 반환한 핸들로 `getPartnerRawState(id, handle)`와 `stopPartnerRaw(id, handle)`을 호출한다. 0은 유효한 요청이 아니다.
2. `CollabSession::startTransport`의 `V2Callbacks::onRawAudio`가 비어 있다. 서명은 `(const contracts::HeaderV2&, const contracts::RawAudioView&, uint64_t arrivalNs)`다. 첫 키에 로컬 요청만 남는다. PCM 포인터는 호출 중에만 유효하므로 그 자리에서 원음 전용 슬롯으로 복사한다. 세션·participantId·epoch·현재 전송 번호를 묶어 검사한다.
3. `CollabTransport::getRawStats()`는 원음 송신·유효 수신·로컬 전달·경유·입력 폐기·출력 폐기를 집계한다. 로컬 전달 수는 유효한 싱크 입력 횟수다. 아직 재생 또는 WAV 기록 완료를 뜻하지 않는다.
4. 기존 재생기의 프레임 선택·ASRC 시계를 공유하고 원음의 PCM·FIR·감쇠·손실 보정은 별도로 관리한다. 웹은 검증된 기존 모노 PCM16을 사용한다. `renderSources`에 원음 출력을 추가하고 실제 원음이 재생 위치를 따라잡은 뒤 녹음 준비를 확정한다. `approved`만 보고 테이크를 시작하면 안 된다.
5. 실제 창 수명, WAV 전 샘플 비교, 네트워크 손실·장시간 실회선 시험은 후속 회차에서 확인해야 한다.

## 커밋 메시지 초안

```text
LiveMix 합방에서 요청한 상대에게 플러그인 전 마이크 원음을 별도 송신

- v2 연결 뒤 원음 지원 조회와 요청 갱신·중지·만료 처리
- 방장 경유 목적지 검증과 네이티브 원음 전용 큐 추가
- 기존 송신 시계에 맞춘 마이크 합산과 독립 ASRC 이력 적용
- Studio 명단·요청 API와 규약·시계·경유·플러그인 차단 시험 추가
```
