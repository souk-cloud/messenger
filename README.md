# messenger — 채팅과 파일 전송이 가능한 GUI 메신저

오픈소스 프로젝트(전공설계) 팀 프로젝트. C 언어, 리눅스 소켓(TCP)·pthread, GTK 3 로 만든 메신저입니다.

- **서버**: 사용자 등록/로그인(비밀번호는 SHA-512 crypt 해시로 저장), 채팅방, 귓속말, 파일 저장·전달
- **GUI 클라이언트**: GTK 3 (로그인 창, 방 목록, 채팅, 참여자, 공유 파일 목록)
- **CLI 클라이언트**: GUI 없이 서버를 시험하는 텍스트 클라이언트 (자동 테스트에도 사용)
- **파일 전송**: FTP 처럼 제어 연결(채팅)과 데이터 연결(파일)을 분리, 서버에 저장되어 나중에 들어온 사람도 받을 수 있음

## 빌드 & 실행 (Ubuntu / WSL2)

```bash
sudo apt install build-essential libcrypt-dev libgtk-3-dev pkg-config
make            # server_bin, cli_client 생성
make gui        # gui_client 생성 (GTK 3 필요)

./server_bin -p 9090 -d ./serverdata     # 서버 (계정/파일은 serverdata/ 에 저장)
./gui_client                             # GUI 클라이언트 (서버 주소 127.0.0.1, 포트 9090)
./cli_client 127.0.0.1 9090 alice pw1234 register   # CLI 클라이언트
make test       # 서버/프로토콜/파일 전송 자동 테스트 (53개)
```

WSL2 에서 GUI 를 띄우려면 Windows 11 (WSLg) 이 필요합니다.

## 기능

| # | 요구사항 | 구현 |
|---|----------|------|
| 1 | 채팅방 구성 + 사용자 등록 서버 | 접속당 스레드, `REGISTER`/`LOGIN`, `JOIN`/`LEAVE`/`ROOMS`/`USERS` |
| 2 | 소켓 채팅 | 방 단위 브로드캐스트 `MSG`, 귓속말 `WHISPER`, 입·퇴장 알림 |
| 3 | GTK GUI 클라이언트 | `client/gui_client.c` |
| 4 | 파일 전송 | `UPLOAD` / `DOWNLOAD` 데이터 연결, 최대 100MB, 서버 저장 |

## 프로토콜 요약 (줄 단위 텍스트, UTF-8)

제어 연결(클라이언트 → 서버): `REGISTER u p`, `LOGIN u p`, `JOIN r`, `LEAVE r`, `ROOMS`, `USERS r`, `MSG r 내용`, `WHISPER u 내용`, `FILES r`, `PING`, `QUIT`

서버 → 클라이언트: `REGISTER_OK`, `LOGIN_OK <토큰>`, `ERR 메시지`, `JOINED r`, `LEFT r`, `SYS r 내용`, `MSG r 보낸이 내용`, `WHISPER 보낸이 받는이 내용`, `ROOMLIST n 방:인원 ...`, `USERLIST r 이름 ...`, `FILE r id 크기 올린이 이름`, `FILES_END r`, `NEWFILE r id 크기 올린이 이름`, `PONG`

데이터 연결(새 TCP 연결, 로그인 때 받은 토큰으로 인증):
```
UPLOAD   <토큰> <방> <크기> <이름>   ->  READY  -> (크기 바이트)  -> UPLOADED <id>
DOWNLOAD <토큰> <방> <id>            ->  FILEINFO <크기> <이름>   -> (크기 바이트)
```

## 저장소 구조

```
common/   proto.[ch]            줄 단위 버퍼 리더, 소켓 유틸, 입력 검증
server/   server.c users.c rooms.c transfer.c server.h
client/   client_core.[ch] cli_client.c gui_client.c
tests/    test_messenger.py run_tests.sh
```

## 팀

- 김소욱: 공통 프로토콜 라이브러리, 서버(접속/세션/명령), 사용자 등록·인증, 채팅방, CLI 클라이언트, 통합 테스트
- 전승준: 파일 전송(서버·클라이언트), 클라이언트 코어, GTK GUI 클라이언트

## 라이선스

MIT License (`LICENSE` 참고)
