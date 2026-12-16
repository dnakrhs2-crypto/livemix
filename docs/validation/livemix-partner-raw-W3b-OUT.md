# LiveMix 합방 상대 원음 녹음 W3b 실측

기준 `d07d3bad` · `livemix-partner-raw` · `gocue-lmpartner` · 2026-12-16

## 판정

**전체 통과 조건을 충족하지 못했다.** 기존 실행기처럼 연결을 3초 안정시킨 측정에서 P2·BOTH·P3·LEAVE·RESTART는 통과했다. OLD는 방장이 구판인 경우 안내 대상이 잘못됐다. WEB은 새 페이지를 만들기 전에 브라우저가 종료되어 미측정이다. 별도로 연결 직후 준비되는 대로 녹음한 P2·BOTH에서 두 번 모두 256프레임씩 원음이 대체됐다.

두 가지 제품 문제와 녹음 전 누적 통계의 해석을 아래에 기록했다. 제품 코드, 방 서버, 웹 클라이언트, 사이트는 수정하지 않았다. 이 PC에서 독립 프로세스와 실제 UDP, 저장소 사본의 독립 방 서버, StudioController, WAV 기록기를 사용했다. 장치 콜백은 기존 Probe의 고해상도 타이머로 구동했다. 스피커·실제 마이크·ASIO 장치와 외부 VST는 열지 않았다. 원격 PC에는 접속하지 않았다.

## 파일과 기능

| 파일 | 작업 |
|---|---|
| `tools/lm_collab017/ProbeV2.cpp` | `StudioProbe`가 실제 `CollabPartnerDirectory`와 `StudioController`를 연결한다. `command`, `snapshot`, `finish`, `close`가 창 수명과 트랙·파일·품질을 다룬다. `TonePlugin`은 `TestGainPlugin`에서 파생했다. `EngineClock::reopen`이 콜백을 멈추고 지정 레이트와 실제 입력 마스크로 엔진을 다시 준비한다. `rawJson`은 기존 시험 접근점으로 전송 통계를 읽는다. |
| `cmake/livemix017/R9.cmake`, `tools/lm_collab017/ProbePackets.h` | Probe의 `CollabTransport.cpp` 컴파일에만 형식이 지정된 패킷 코덱 오버로드를 포함한다. 기존 코덱 호출이 성공하면 Kind 15의 원본 번호·요청자 배열별로 센다. VS 프로젝트에서 LiveMix 대상에는 포함되지 않음을 확인했다. |
| `tools/lm_collab017/partners.py` | `Native`, `WebGuest`, `local_server`를 재사용한다. 새 출력 폴더, 7개 케이스, 구판의 두 역할, 검증 결과와 요약, 조기 녹음 재현을 담당한다. |
| `tools/lm_collab017/recordings.py`, `partner_audio.py` | `read_wav`의 기본값은 스테레오 PCM24다. 웹 트랙은 모노를 명시한다. `inspect_take`, `inspect_file`, `inspect_ring`이 독립적으로 WAV 정수, 주파수, 채널, 시점, 품질과 일반 OBS 링을 검사한다. |
| `tools/lm_collab017/soak.py`, `endpoint.py` | `P2-roomc` 전용 로컬 방 서버와 역할, 시작·종료 동기화, 송수신과 파일 검사를 추가했다. 기존 기본 실행 목록은 유지했다. |
| `tools/lm_collab017/test_partners.py` | roomc 배치·요청·검사와 오염 신호를 넣은 WAV, 웹 모노 판정기 단위 시험 5개다. |

## 명령과 상태

기존 `--v2 CONFIG.json`과 schema 2를 유지했다. Probe 출력 폴더의 `command.json`에 정수 `id`를 증가시키며 한 건씩 쓴다. `status.json`의 `commandId`가 같을 때 `commandOk`로 요청 수락 여부를 확인한다. 준비 여부는 별도로 트랙의 `readyToRecord`를 본다.

| 명령 예 | 의미 |
|---|---|
| `{"id":1,"action":"tone","hz":967}` | 송신기 첫 마이크 채널 체인에 입력을 지우고 지정 주파수의 피크 0.5 사인파를 양 채널에 쓰는 플러그인을 추가 |
| `{"id":2,"action":"studioOpen"}` | 출력 하위 `studio/session-번호/take.lmrec` 새 세션. WAV는 같은 폴더의 `Audio Files` |
| `{"id":3,"action":"studioArm","nick":"R9-N1","on":true}` | 이름이 일치하는 상대의 ●. 동명이인이면 거절. 끌 때는 `false` |
| `{"id":4,"action":"studioMic","on":true}` | 자기 마이크 트랙의 ●. 끌 때는 `false` |
| `{"id":5,"action":"studioRecord"}` | 준비된 트랙으로 녹음 시작. 거절 이유는 `studio.detail` |
| `{"id":6,"action":"studioStop"}` | 정지 후 확정된 클립과 트랙 품질을 수집하고 세션을 저장 |
| `{"id":7,"action":"studioClose"}` | 녹음 정지, `cancelPartnerRequests`, `windowClosed`, 컨트롤러 파괴 |
| `{"id":8,"action":"reopen","rate":44100}` | 송신기 콜백을 재시작한다. 44100·48000·96000 지원, 생략하면 현재 레이트 |

| JSON 위치 | 값 |
|---|---|
| `studio` | `open`, `recording`, `detail`, `file`, `playhead`, `tracks[]`, `files[]`. 창을 닫아도 파일 이력은 유지한다. |
| `studio.tracks[]` | 공통 `id,partner,armed`. 상대에는 `nick,web,participantId,status,failure,canArm,canDisarm,armRequested,readyToRecord,streamEpoch,connection,handle,wireRequest,realFrames,missingFrames,concealedFrames,latePackets,lossPercent,longestGapMs,quality`가 있다. 연결이 풀리면 해당 연결의 번호와 핸들은 생략한다. 상태 문자열은 W2 열거형 이름과 같다. |
| `studio.files[]` | `trackId,partner,nick,path,position,frames,channels`와 상대 트랙의 `quality`. 자기 마이크의 nick은 빈 문자열이다. |
| `quality` | 장치 프레임 단위다. `frames`는 테이크 전체, `silentFrames`는 블록 누락, `longestGapFrames`는 최장 연속 블록 누락, `concealedFrames`는 재생기 메움, `playoutSilentFrames`는 재생기 0 채움이다. |
| `raw` | `sending`은 자기 원음 송신 티켓 유무다. 전송 계층이 보고하는 `sent,received,delivered,relayed,droppedInput,droppedOutput`은 각각 송신 성공, 검증을 통과한 수신, 로컬 전달, 경유 송신, 두 큐 폐기 수다. `sent`에는 `relayed`가 포함된다. |
| `raw.paths[]` | `origin,requesters[],encoded,decoded`. 수신 검증 전 정상 디코드 수와 송신 직전 인코드 수를 프로세스 수명 동안 키 조합별로 기록한다. 두 요청자가 든 업로드는 한 건이다. 전송 계층 카운터는 퇴장 때 초기화된다. 전환 중 지난 키로 도착한 패킷은 디코드 후 거절될 수 있다. 케이스 JSON의 `notAccepted`는 디코드 수에서 수신 승인 수를 뺀 값이다. |
| `toneHz`, `rateChanges[]` | 삽입 톤 주파수, 재시작 당시 누적 콜백 프레임과 변경 레이트다. |

## 수치 판정 근거

- 기존 Probe가 대신 내는 마이크 신호는 H 700/1100Hz, N1 1700/2300Hz, N2 2900/3100Hz, 웹 3700Hz 모노다. 피크 0.12에 0.5초마다 2ms 표시음이 들어간다. 실제 사람 목소리의 음질 평가는 하지 않았다.
- WAV를 다시 열어 부호를 확장한 24비트 정수를 8388608로 나눈다. 헤더와 읽은 바이트 수, 레이트 48kHz, 채널 수, Studio 클립과 품질 길이, 같은 테이크의 시작 위치와 프레임 수를 대조한다. 앞의 연속 0은 사인파 영점에 해당할 수 있는 1프레임까지만 허용하고 첫 10ms 양쪽 신호가 0.084를 넘어야 한다.
- 10ms마다 기대 주파수의 사인·코사인으로 투영한다. 상관은 위상에 무관한 투영 진폭을 `√2 × RMS`로 나눈 값의 채널별 중앙값 중 작은 값이다. 각 반송파는 10ms에 정수 주기가 들어간다. 깨끗한 PCM24 기준 4종은 0.99999999 이상, 다음 사람의 주파수로 비교하면 최대 0.000000034였다. 기준은 0.98 이상이다. 이때 해당 주파수의 에너지 비율은 96.04% 이상이다. 정상 구간에서는 진폭 중앙값이 0.084~0.156이어야 하고 0.084 미만인 창이 없어야 한다. 퇴장과 재시작은 별도로 앞뒤를 검사한다.
- 1초 Hann 창을 0.5초씩 옮기고 끝에 맞춘 창을 추가한다. 진폭은 `2 × |FFT| / sum(window)`이며 ±5Hz와 전 채널·전 창에서 가장 큰 값을 dBFS로 바꾼다. 967Hz와 다른 참가자 반송파는 각각 **−60 dBFS 미만**이어야 한다. 0.001 피크, 시험 플러그인의 0.5 피크 대비 약 54dB 감쇠다. 3초 PCM24 기준의 967Hz 값은 H −142.82, N1 −147.25, N2 −149.53, 웹 신호 −151.70 dBFS였다. N1에 967Hz 피크 0.002를 섞은 검출 시험은 −53.98 dBFS로 실패했고, N2 신호 10%를 섞은 경우도 실패했다. 초기 0.2초 창은 재충전 경계의 광대역 성분까지 크게 잡아 최종 판정에 기존 분석 도구의 1초 창을 적용했다. 파형 공백 판정은 별개로 유지했다.
- 일반 줄은 같은 수신기의 녹음 명령 사이 OBS 상대 링에서 시작·끝 각 1초 양쪽 채널의 967Hz가 −12 dBFS를 넘어야 한다. 예상 −6.02 dBFS의 절반 진폭 이상이다. LEAVE의 마지막은 −60 dBFS 미만이어야 한다. 이 검사는 지정 주파수와 시험 신호에 대한 측정이다. 임의의 효과가 한 샘플도 들어가지 않았다는 수학적 증명에는 W3a의 정수 비교처럼 기준 샘플이 필요하다.
- P2는 원음 패킷 송신 수와 상대 디코드 수, 전송 계층 수신과 로컬 전달을 대조한다. 녹음 전후 `missingFrames`·`latePackets` 증가량과 해당 테이크의 메움·두 무음 수가 모두 0이어야 한다. 요청 직후 버퍼링부터 쌓인 누계는 별도로 남겼다. 명령 처리 주기가 약 100ms이므로 녹음 시작 승인에서 20초를 잰 뒤 정지 명령을 처리하기까지의 실제 파일 길이를 기록했다.

## 같은 PC 실측

최종 네이티브 측정은 `w3b-measured`다. WEB은 일곱 케이스를 실행한 `w3b-local`에서 페이지 생성에 실패했다. 두 실행에서 네이티브 판정은 같았다. 표의 화살표는 원음 주인에서 녹음하는 사람 방향이다. 손실 칸은 **녹음 중 재생기 누락 증가 / 테이크 메움 / 재생기 0 / 블록 누락** 순이며 모두 장치 프레임이다. 늦은 패킷 증가량은 전체 네이티브 트랙에서 0이었다. 송신 수는 ●가 켜진 구간 전체다.

| 케이스와 방향 | 판정 | PCM24 프레임 · 초 | WAV 톤 / 일반 톤 dBFS | 상관 | 손실 4종 | 송신 패킷 |
|---|---|---:|---:|---:|---|---:|
| P2 N1 → H | 통과 | 965,504 · 20.1147 | −146.68 / −6.10 | 0.99999712 | 0 / 0 / 0 / 0 | 8,249 |
| BOTH N1 → H | 통과 | 252,288 · 5.2560 | −146.57 / −6.07 | 0.99999431 | 0 / 0 / 0 / 0 | 2,437 |
| BOTH H → N1 | 통과 | 252,544 · 5.2613 | −142.06 / −6.02 | 0.99999992 | 0 / 0 / 0 / 0 | 2,350 |
| P3 N1 → H | 통과 | 248,448 · 5.1760 | −146.85 / −6.04 | 0.99999778 | 0 / 0 / 0 / 0 | 2,483 |
| P3 N2 → H | 통과 | 248,448 · 5.1760 | −149.34 / −6.04 | 0.99999591 | 0 / 0 / 0 / 0 | 2,467 공통 업로드 |
| P3 N2 → H → N1 | 통과 | 253,056 · 5.2720 | −149.47 / −6.24 | 0.99996336 | 0 / 0 / 0 / 0 | 2,359 경유 |
| WEB 웹 → H·N1 | 차단 | 미측정 | 미측정 | 미측정 | 미측정 | 미측정 |
| OLD 구판 손님 | 통과 | 녹음 거절 | 해당 없음 | 해당 없음 | 해당 없음 | 새 판에서 0 |
| OLD 구판 방장 | **실패** | 녹음 거절, 안내 대상 오류 | 해당 없음 | 해당 없음 | 해당 없음 | 새 판에서 0 |
| LEAVE N1 → H | 통과 | 262,400 · 5.4667 | −92.40 / −6.03 | 0.99999824 | 0 / 0 / 0 / 131,328 | 1,176 |
| RESTART N1 → H | 통과, 아래 재충전 관찰 | 262,912 · 5.4773 | −83.94 / −6.36 | 0.99995373 | 444 / 239 / 17 / 6,912 | 2,514 |

- P2의 마이크 WAV도 위치 0, 길이 965,504프레임이며 두 파일 모두 시작 연속 0은 0프레임이었다. 전송 8,249, 수신 승인 8,249, 로컬 전달 8,249, 두 큐 폐기 0이었다.
- BOTH의 ●를 양쪽에서 끈 후 157ms 만에 두 송신 티켓이 꺼졌으며, 창을 열어 둔 채 추가 1초 동안 송신 증가가 없었다. P2와 P3의 창 닫기는 각각 203ms였다. 모든 케이스의 요청 전 원음 송신은 0이었다.
- P3에서 N2의 2,467개 중 H 단독 108개, H와 N1 공통 2,333개, N1 단독 26개였다. H 수신 4,950개 중 로컬 전달 4,924개, N1 경유 2,359개였다. N1은 N2만 받았고 N2가 받은 원음은 0개였다. 세 파일의 다른 사람 반송파 최댓값은 −123.99 dBFS였다.
- LEAVE에서 마이크는 끝까지 계속됐다. 상대 WAV 끝 131,328프레임은 좌우 모두 정확히 0이었고 최장 블록 누락과 같았다. 재입장 시 참가자 번호 2→3, 새 연결, 동일 트랙 ID, 요청·● 꺼짐, 다시 켤 수 있는 상태였다.
- RESTART에서 송신 48→44.1kHz, 방·수신 장치 48kHz를 유지했다. 녹음 중 6,912프레임(144ms) 공백과 품질 집계가 일치했다. 연결과 Studio 핸들은 유지되고 epoch와 전송 번호는 1→2가 됐다. 정지 뒤 같은 44.1kHz로 다시 열자 둘 다 3이 되고 준비 상태로 복귀했다. 재생기 누락 444는 새 epoch의 준비 구간을 포함한다. 테이크에 기록된 블록 누락과 독립인 계수다.

## 제품에서 재현된 문제

### 1. 입장 직후 녹음하면 원음 준비 완료 이후에도 초기 재충전이 테이크에 남는다

1. 아래 명령의 `--immediate --cases P2 BOTH`로 방에 입장하고 즉시 톤을 넣는다. 상대 ●를 켜고 `readyToRecord`와 `armed`가 참인 첫 시점에 녹음한다.
2. P2에서 첫 명령 시 버퍼 목표 10ms, 정지 때 5.3891ms였다. N1이 보낸 원음 8,194개 전부를 H가 받았다. 녹음 시작 시 누계 480, 종료 시 736으로 256프레임 증가했다. 늦은 패킷은 0개였다.
3. 첫 재생 시각과 WAV·OBS 링을 대조한다. P2의 첫 일반 소리는 수신기 88,448프레임, 테이크 시작은 123,520프레임이었다. WAV와 일반 링의 첫 연속 무음은 테이크 기준 **같은 12,655프레임**에서 시작했다. 일반 링 17프레임, PCM24 WAV 18프레임이었다. 테이크 품질은 239프레임 메움과 17프레임 0 채움이었다. WAV에 연속 0으로 나타나는 샘플과 재생기가 분류한 프레임은 구분한다.

| 즉시 녹음 | 결과 | 프레임 · 초 | WAV 톤 / 일반 톤 dBFS | 상관 | 메움 / 재생기 0 | 송신 |
|---|---|---:|---:|---:|---|---:|
| P2 N1 → H | 실패 | 963,456 · 20.0720 | −86.41 / −6.87 | 0.99999921 | 239 / 17 | 8,194 |
| BOTH N1 → H | 실패 | 246,528 · 5.1360 | −102.28 / −6.11 | 0.99999727 | 239 / 17 | 2,341 |
| BOTH H → N1 | 실패 | 246,272 · 5.1307 | −93.20 / −6.42 | 0.99999871 | 239 / 17 | 2,299 |

BOTH 양쪽의 일반 링과 WAV도 각각 4,975·4,847프레임에서 동시에 무음이 시작됐다. RESTART에서도 새 epoch 복귀 후 180,207프레임에서 같은 짧은 공백이 한 번 더 있었다. 이 관측은 UDP가 모두 도착해도 녹음 중 재충전이 생길 수 있음을 보여 준다.

코드상 `CollabPlayout.cpp` 49–86줄에서 첫 1초의 패킷으로 버퍼 목표를 다시 계산한다. 362–367줄은 차이가 패킷 한 개보다 크면 `beginRefill(raw)`을 호출한다. `CollabRawPlayout.cpp` 21·92·154–170줄은 원음의 마지막 출력을 5ms 감쇠한다. 48kHz에서 240프레임이며 128프레임 콜백 두 번 중 이득이 양수인 239프레임과 나머지 17프레임으로 측정값과 일치한다. 이때 준비 상태는 이미 `receiving`이다. 안정화한 측정에서도 별도 실패 결과를 지우지 않았다.

또한 안정화한 P2에서도 ●를 켠 직후 아직 원음이 들어오지 않은 구간이 누계에 잡혔다. 시작 시 `missingFrames=479`, `lossPercent=4.9927`이고 정지 때도 479프레임, 0.04918%였다. 테이크의 세 가지 대체 프레임은 모두 0이었다. `CollabRawPlayout::load`가 프레임을 찾기 전에 `started=true`를 설정하므로 첫 유효 원음 전의 일부 프레임도 누락으로 집계된다. 표시 통계와 실제 파일 품질을 구별해야 한다.

### 2. 구판 방장이 무응답일 때 새 손님에게 업데이트를 요구한다

1. 구판이 방장으로 방을 만든다. 새 판 N1·N2가 차례로 들어온다.
2. N1에서 `studioOpen` 뒤 N2 지원 조회가 끝나면 `studioArm`을 시도한다.
3. 기대한 `hostUpdateRequired` 대신 `unsupportedLegacy`가 유지된다. `canArm=false`, `commandOk=false`, `armRequested=false`이며 시도 자체는 거절된다. 직접 연결한 구판 손님도 같은 상태인데 이 경우는 안내가 맞다.

`CollabRawControl.cpp` 126–133줄은 방장 조회 시간 초과를 `noResponse`로 반환한다. 방장이 응답하면서 경유 기능이 빠진 경우에만 `hostLegacy`다. `CollabPartnerDirectory.cpp` 21–25줄이 무응답을 `unsupportedLegacy`로 옮기고, `ui/studio/StudioTrackHeaders.cpp` 48–53줄은 해당 손님의 이름을 넣어 업데이트를 안내한다. 화면을 띄우지 않고 실제 상태와 문구 분기를 대조했다.

지정된 구판 사본의 Windows 파일·제품 버전이 **0.17.3**으로 표시돼, W1a 직전 `84fe7317`의 원본 소스를 현재 작업 폴더 안에 임시로 풀어 **0.32.1**을 별도 빌드했다. 두 실행 파일로 각각 양쪽 역할을 시험했다. 결과는 같았다. 양쪽 시그널링의 `appVersion`은 0.17.0으로 동일해서 판정에 사용하지 않았다.

| 실행 파일 | Windows 파일 버전 | SHA-256 |
|---|---|---|
| 이번 Probe | 0.32.1 | `193a68e33a714af634a65680d68916dbfff388eb86b28b9814b23dec94ed6f1f` |
| 지정 `old_probe` 사본 | 0.17.3 | `1922b9668d504688f41afec0934c94c00586df557e9d5bb4f15bf214729dd738` |
| `84fe7317` 빌드 | 0.32.1 | `f92c58e20a39f1a85dc7ac6809a84082c67ccd75831e9fb164ec0db5d5534aba` |

## 회귀 시험과 미측정 범위

- 지정 CMake `local-release`의 `LiveMixCollabProbe` 빌드 통과. 기존 `test_soak.py` 7개와 신규 `test_partners.py` 5개 전부 통과했다.
- 신규 시험은 `test_roomc_uses_the_two_native_endpoints_and_local_test_server`, `test_roomc_host_arms_mic_and_guest_before_recording`, `test_roomc_host_needs_processed_ring_and_clean_raw_take`, `test_tone_floor_and_foreign_voice`, `test_web_mono_pcm16_at_studio_pcm24_depth`다.
- 기존 `run.py --suite all --seconds 4`는 **15개 중 11개 통과, 4개 차단**으로 종료 코드 1이다. `nnn, nn, v1, native-rtt, record-44100, record-48000, record-96000, record-late-seat, record-split, checkpoint-wav, checkpoint-mp3`가 통과했다. `nnw, nw, web-rtt, record-web`은 브라우저 차단이다.
- Chrome 사전 확인, 기본 Playwright Chromium 회귀 시험, Edge의 WEB에서 모두 `BrowserContext.new_page`가 `TargetClosedError`로 종료됐다. Edge 로그에 `GPU process exited unexpectedly: exit_code=-1073741790`(0xC0000022, 접근 거부), `GPU process isn't usable`이 남았다. `chromium_sandbox=True`, 숨은 바탕화면, 임시 프로필, 가짜 마이크와 음소거 설정을 유지했다. WEB은 H·N1 네이티브 연결까지 진행했다. 페이지가 생성되지 않아 브라우저 원음 모노 WAV와 웹 송수신은 확인할 수 없었다. 모노 판정기 단위 시험은 브라우저 검증에 포함하지 않았다.

## 실행과 증거

저장소 루트의 PowerShell 기준이다. 기록·출력 경로는 매 실행마다 새 이름으로 바꾼다. 로컬 실행기는 제공된 숨은 바탕화면 실행기 안에서 동작했다. Probe마다 별도 프로필, OBS 링과 포트를 사용한다. 기존 `run.py`는 아래처럼 실행 프로세스에서 BelowNormal 우선순위 제한을 걸었다. 신규 `partners.py`는 직접 제한을 건다.

```powershell
$root = (Get-Location).Path
$py = (Get-Command python.exe).Source
$hidden = 'C:/Users/claude/tools/claude_harness/run_tests_hidden_desktop.py'
$kit = "$root/tools/lm_collab017"
$out = "$kit/artifacts"
$logs = "$root/build/vs2022"
$env:PYTHONDONTWRITEBYTECODE = '1'
$env:PYTHONUTF8 = '1'
$env:OPENBLAS_NUM_THREADS = '1'
& C:/Users/claude/tools/cmake/bin/cmake.exe --build --preset local-release --target LiveMixCollabProbe -- -m '-v:m' -nologo

python $hidden --timeout 900 --idle 0 $py "$logs/w3b-local.log" -B "$kit/partners.py" --output "$out/w3b-local" --channel msedge
python $hidden --timeout 900 --idle 0 $py "$logs/w3b-measured.log" -B "$kit/partners.py" --output "$out/w3b-measured" --cases P2 BOTH P3 OLD LEAVE RESTART
python $hidden --timeout 900 --idle 0 $py "$logs/w3b-immediate.log" -B "$kit/partners.py" --output "$out/w3b-immediate" --immediate --cases P2 BOTH
python $hidden --timeout 900 --idle 0 $py "$logs/w3b-web-check.log" -B "$kit/partners.py" --output "$out/w3b-web-check" --cases WEB --channel chrome

$launch = "import sys,os,runpy;sys.stdout.reconfigure(encoding='utf-8');os.chdir(r'$root');sys.path.insert(0,r'$kit');from telemetry import lower_priority,priority_job;lower_priority();job=priority_job();sys.argv=sys.argv[1:];runpy.run_path(sys.argv[0],run_name='__main__')"
python $hidden --timeout 1600 --idle 0 $py "$logs/w3b-regression.log" -B -c $launch "$kit/run.py" --suite all --seconds 4 --output "$out/w3b-regression"
python $hidden $py "$logs/w3b-soak.log" -B -c $launch "$kit/test_soak.py" -v
python $hidden $py "$logs/w3b-partners-test.log" -B -c $launch "$kit/test_partners.py" -v
```

최초 Chrome 확인은 `browser.py --channel chrome`으로 했다. 위 `--cases WEB --channel chrome`은 브라우저가 정상 동작하는 환경의 재실행용이다. 이번 전체 WEB 실행은 Edge와 독립 TEMP·TMP, `DEBUG=pw:browser`를 사용했다. 기본 Chromium은 기존 회귀 시험에서 확인했다.

0.32.1 대조본은 `git archive`로 `84fe7317`에서 빌드에 필요한 원본을 `build/o3b`에 풀고 현재 폴더의 `CMakeUserPresets.json`을 복사해 구성했다. 해당 디렉터리에서 지정 CMake의 `--preset local -DGOCUE_BUILD_RECORDER=OFF`와 위 Probe 빌드를 실행했다. 아래는 그 사본을 사용한 추가 시험이다. 종료 후 임시 소스와 빌드를 정리했다.

```powershell
$prior = "$root/build/o3b/build/vs2022/LiveMixCollabProbe_artefacts/Release/LiveMixCollabProbe.exe"
python $hidden $py "$logs/w3b-old0321.log" -B "$kit/partners.py" --output "$out/w3b-old0321" --cases OLD --old-probe $prior
```

실제 판정은 각 실행의 `summary.json`과 케이스별 `result.json`에 있다. `w3b-checks`는 초기에 0.2초 창과 전송 승인 수를 사용했던 진단 실행이다. 첫 시도에서 LEAVE의 퇴장 후 일반 링에도 톤을 요구했던 오류를 고쳤다. RESTART에서 디코드 2,394개 중 2,393개가 승인된 사례를 보고 디코드와 승인 카운터를 분리했다. 최종 결과는 `w3b-measured`와 `w3b-immediate`를 사용한다.

**검증 자료**는 `build/vs2022/w3b-evidence.zip`에 보관했다. SHA-256은 `3e14a310834d678c6ed930611a00fd7c423ba4851f80069c7f075ba72183a796`이다. 실행별 요약 6개, 판정 JSON과 실행 로그, 최종·즉시 녹음의 WAV 15개, 세션 12개와 녹음 측의 8채널 `capture.f32` 12개를 포함한다. 임시 프로필과 초대 파일은 제외했다. ZIP 내 경로는 작업 폴더 상대 경로다. JSON 속 절대 경로는 실행 시점의 값이다. 압축 검사를 마치고 원본 임시 폴더를 삭제했다.

## roomc 인계

**구현·단위 시험만 완료했다.** 아래는 클로드가 두 PC에서 실행할 명령이다. `--studio-bind`는 roomc에서 접근 가능한 이 PC의 사설 IPv4 주소다. 예시 주소는 기존 soak 설정을 따른다. 해당 주소의 TCP 8897과 두 PC 사이의 UDP 통신이 가능해야 한다.

```powershell
python $hidden $py "$logs/w3b-roomc-prepare.log" -B "$kit/soak.py" prepare --pcs roomc
python $hidden --timeout 900 --idle 0 $py "$logs/w3b-roomc.log" -B "$kit/soak.py" run --cases P2-roomc --seconds 20 --studio-bind 192.168.0.135 --studio-port 8897 --keep-audio --output "$out/w3b-roomc-01"
python $hidden $py "$logs/w3b-roomc-cleanup.log" -B "$kit/soak.py" cleanup --pcs roomc
```

- 준비 대상은 roomc 하나다. 기존 원격 준비 과정이 측정 도구와 필요한 파일을 복사하고 전용 방화벽 그룹을 준비한다. 이 PC에서는 현재 작업 폴더의 빌드를 사용한다. 두 Probe의 SHA-256이 같은지 확인한다.
- 전용 케이스는 이 PC의 `endpoint.lan_server`로 저장소 방 서버를 띄우고 양쪽에 같은 시험 URL을 준다. 기본 운영 서버 주소를 사용하지 않는다. 방장은 UPnP를 끄고, N1은 967Hz 플러그인을 삽입한다. 양쪽 준비 후 시작 신호를 받아 H가 자기 마이크와 N1을 함께 녹음한다.
- `P2-roomc/host@local/result.json`의 `recordings[0]`에서 상대·마이크 파일, 일반 링, 손실 판정을 확인한다. `native1@roomc/result.json`에는 송신 증가와 반대쪽 일반 줄 판정이 들어간다. `--keep-audio`로 호스트 WAV를 남긴다. 원격 정리는 기존 도구의 roomc 실행 폴더·방화벽 그룹 정리 동작을 따른다.

## 커밋 메시지 초안

```text
LiveMix 합방 상대 원음 녹음의 다중 프로세스 실측 도구 추가 (W3b)

- ProbeV2에서 실제 Studio 요청·녹음·닫기, 시험 톤과 장치 재시작 구동
- 원음 요청자 조합별 패킷, PCM24 WAV, OBS 링과 테이크 품질 대조
- 같은 PC 7개 케이스와 입장 직후 재충전 재현, roomc P2 및 단위 시험 추가
- 구판 방장 안내 오류와 브라우저 실행 제한 기록
```
