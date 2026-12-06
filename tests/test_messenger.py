#!/usr/bin/env python3
"""메신저 서버 통합 테스트. 사용: test_messenger.py <서버실행파일> <cli_client>
서버를 임시 디렉터리/포트로 직접 띄워서 프로토콜 전체를 검증한다."""
import hashlib, os, random, shutil, socket, subprocess, sys, tempfile, threading, time

SERVER, CLI = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
PASS = FAIL = 0

def check(name, cond, extra=""):
    global PASS, FAIL
    if cond: PASS += 1; print(f"  [PASS] {name}")
    else:    FAIL += 1; print(f"  [FAIL] {name} {extra}")

class Conn:
    def __init__(self, port):
        self.s = socket.create_connection(("127.0.0.1", port), timeout=5)
        self.buf = b""
        self.token = None
    def send(self, line): self.s.sendall((line + "\n").encode())
    def recv(self, timeout=3):
        end = time.time() + timeout
        while b"\n" not in self.buf:
            left = end - time.time()
            if left <= 0: return None
            self.s.settimeout(left)
            try:
                d = self.s.recv(65536)
            except (socket.timeout, TimeoutError):
                return None
            if not d: return None
            self.buf += d
        line, self.buf = self.buf.split(b"\n", 1)
        return line.decode()
    def until(self, prefix, timeout=3):
        end = time.time() + timeout
        while time.time() < end:
            l = self.recv(max(0.1, end - time.time()))
            if l is None: return None
            if l.startswith(prefix): return l
        return None
    def drain(self, quiet=0.3):
        out = []
        while True:
            l = self.recv(quiet)
            if l is None: return out
            out.append(l)
    def close(self):
        try: self.s.close()
        except OSError: pass

LOG = None
def start_server(port, datadir):
    p = subprocess.Popen([SERVER, "-p", str(port), "-d", datadir], stderr=open(LOG, "a"))
    for _ in range(50):
        try: socket.create_connection(("127.0.0.1", port), timeout=0.2).close(); return p
        except OSError: time.sleep(0.1)
    raise RuntimeError("서버 시작 실패")

def login(port, user, pw, register=True):
    c = Conn(port)
    if register:
        c.send(f"REGISTER {user} {pw}"); c.until("REGISTER_OK")
    c.send(f"LOGIN {user} {pw}")
    l = c.until("LOGIN_OK")
    c.token = l.split()[1] if l else None
    return c

def data_upload(port, token, room, name, data):
    s = socket.create_connection(("127.0.0.1", port), timeout=10)
    f = s.makefile("rb")
    s.sendall(f"UPLOAD {token} {room} {len(data)} {name}\n".encode())
    r = f.readline().decode().strip()
    if r != "READY": s.close(); return r
    s.sendall(data)
    r = f.readline().decode().strip(); s.close(); return r

def data_download(port, token, room, fid):
    s = socket.create_connection(("127.0.0.1", port), timeout=10)
    f = s.makefile("rb")
    s.sendall(f"DOWNLOAD {token} {room} {fid}\n".encode())
    h = f.readline().decode().strip()
    if not h.startswith("FILEINFO"): s.close(); return h, None
    size = int(h.split()[1]); data = b""
    while len(data) < size:
        chunk = f.read(size - len(data))
        if not chunk: break
        data += chunk
    s.close(); return h, data

def main():
    global LOG
    tmp = tempfile.mkdtemp(prefix="msgtest_")
    LOG = os.path.join(tempfile.gettempdir(), "msgserver_%d.log" % os.getpid())
    open(LOG, "w").close()
    port = random.randint(20000, 40000)
    srv = start_server(port, tmp)
    try:
        print("\n== 1. 사용자 등록 / 로그인 ==")
        c = Conn(port)
        c.send("REGISTER alice pw1234"); check("가입 성공", c.until("REGISTER_OK") is not None)
        c.send("REGISTER alice pw1234"); check("중복 아이디 거부", (c.until("ERR") or "").startswith("ERR"))
        c.send("REGISTER a pw1234");     check("너무 짧은 아이디 거부", c.until("ERR") is not None)
        c.send("REGISTER bad!name pw1234"); check("허용 안 되는 문자 거부", c.until("ERR") is not None)
        c.send("REGISTER bob abc");      check("짧은 비밀번호 거부", c.until("ERR") is not None)
        c.send("MSG lobby hi");          check("로그인 전 명령 거부", "로그인" in (c.until("ERR") or ""))
        c.send("LOGIN alice wrongpw");   check("틀린 비밀번호 거부", c.until("ERR") is not None)
        c.send("LOGIN nobody pw1234");   check("없는 사용자 거부", c.until("ERR") is not None)
        c.send("LOGIN alice pw1234");    l = c.until("LOGIN_OK")
        check("로그인 성공 + 32자 토큰", l is not None and len(l.split()[1]) == 32)
        check("로그인 후 lobby 자동 입장", c.until("JOINED lobby") is not None)
        c2 = Conn(port); c2.send("LOGIN alice pw1234")
        check("같은 아이디 중복 로그인 거부", "이미 접속" in (c2.until("ERR") or "")); c2.close()
        with open(os.path.join(tmp, "users.db")) as f: db = f.read()
        check("비밀번호는 평문이 아닌 crypt 해시로 저장", "pw1234" not in db and "$6$" in db)
        c.close()

        print("\n== 2. 채팅 / 방 ==")
        a = login(port, "alice2", "pw1234"); b = login(port, "bob", "pw1234"); d = login(port, "carol", "pw1234")
        time.sleep(0.3); a.drain(); b.drain(); d.drain()
        a.send("MSG lobby 안녕하세요 hello")
        la, lb = a.until("MSG"), b.until("MSG")
        check("방 전체 브로드캐스트 (본인 포함)", la == lb == "MSG lobby alice2 안녕하세요 hello", f"{la!r} {lb!r}")
        b.send("JOIN game"); check("방 생성/입장", b.until("JOINED game") is not None)
        a.drain(); d.drain()
        b.send("MSG game 비밀 대화")
        check("참여자는 메시지 수신", b.until("MSG game") is not None)
        check("방에 없는 사람은 수신 못 함", a.until("MSG game", 0.5) is None and d.until("MSG game", 0.5) is None)
        a.send("MSG game 몰래 보내기"); check("참여 안 한 방에 전송 거부", a.until("ERR") is not None)
        a.send("JOIN game"); a.until("JOINED game")
        ul = None
        end = time.time() + 2
        while time.time() < end:
            l = a.until("USERLIST game", 0.5)
            if l and "alice2" in l and "bob" in l: ul = l; break
        check("입장 시 참여자 목록 갱신 전송", ul is not None)
        a.send("ROOMS"); rl = a.until("ROOMLIST")
        check("방 목록과 인원수", rl is not None and "lobby:3" in rl and "game:2" in rl, rl)
        a.send("WHISPER bob 우리끼리"); 
        check("귓속말 수신자", b.until("WHISPER alice2 bob 우리끼리") is not None)
        check("귓속말 발신자 에코", a.until("WHISPER alice2 bob") is not None)
        a.send("WHISPER nobody x"); check("없는 사용자 귓속말 오류", a.until("ERR") is not None)
        d.send("MSG lobby " + "가" * 900); check("긴(UTF-8 2700바이트) 메시지는 거부", d.until("ERR") is not None)
        d.send("MSG lobby 살아있나"); check("긴 메시지 이후에도 연결 유지", d.until("MSG lobby carol") is not None)
        d.send("FOO bar"); check("알 수 없는 명령 오류", d.until("ERR") is not None)
        b.drain(); a.drain()
        a.send("LEAVE game"); check("방 나가기", a.until("LEFT game") is not None)
        check("남은 사람에게 퇴장 알림", b.until("SYS game alice2") is not None)
        d.close()
        time.sleep(0.3)
        check("접속 종료 시 방에 퇴장 알림", a.until("SYS lobby carol", 2) is not None)

        print("\n== 3. 파일 전송 ==")
        data = os.urandom(5 * 1024 * 1024 + 123)
        sha = hashlib.sha256(data).hexdigest()
        a.drain(); b.drain()
        b.send("JOIN lobby"); b.drain()
        r = data_upload(port, a.token, "lobby", "../../etc/pass wd:test.bin", data)
        check("5MB 업로드 성공", r.startswith("UPLOADED"), r)
        fid = r.split()[1]
        nf = b.until("NEWFILE lobby", 2)
        check("방 전원에게 NEWFILE 알림 + 이름 정화", nf is not None and nf.endswith("alice2 pass_wd_test.bin"), nf)
        h, got = data_download(port, b.token, "lobby", fid)
        check("다른 사용자가 내려받은 파일 SHA-256 일치", got is not None and hashlib.sha256(got).hexdigest() == sha)
        check("FILEINFO 크기/이름", h == f"FILEINFO {len(data)} pass_wd_test.bin", h)
        check("잘못된 토큰 업로드 거부", data_upload(port, "0"*32, "lobby", "x.txt", b"x").startswith("ERR"))
        check("잘못된 토큰 다운로드 거부", data_download(port, "0"*32, "lobby", fid)[0].startswith("ERR"))
        b.send("JOIN other"); b.until("JOINED other")
        check("방에 없는 사용자 업로드 거부", data_upload(port, a.token, "other", "x.txt", b"x").startswith("ERR"))
        check("다른 방 번호로 다운로드 거부", data_download(port, b.token, "other", fid)[0].startswith("ERR"))
        check("없는 파일 번호 거부", data_download(port, b.token, "lobby", "9999")[0].startswith("ERR"))
        s = socket.create_connection(("127.0.0.1", port)); s.sendall(f"UPLOAD {a.token} lobby 999999999 big.bin\n".encode())
        check("100MB 초과 거부", s.makefile().readline().startswith("ERR")); s.close()
        s = socket.create_connection(("127.0.0.1", port)); f = s.makefile("rb")
        s.sendall(f"UPLOAD {a.token} lobby 1000 cut.bin\n".encode()); f.readline(); s.sendall(b"x" * 100); s.shutdown(socket.SHUT_RDWR); s.close()
        time.sleep(0.3); a.send("FILES lobby")
        files = []
        while True:
            l = a.until("FILE", 2)
            if l is None or l.startswith("FILES_END"): break
            files.append(l)
        check("중간에 끊긴 업로드는 목록에 남지 않음", len(files) == 1 and "cut.bin" not in files[0], files)
        check("저장소에 임시 파일이 남지 않음", not any(n.startswith("tmp_") for n in os.listdir(os.path.join(tmp, "files"))))
        check("FILE 목록에 올린 사람/크기", files and files[0].split()[:5] == ["FILE", "lobby", fid, str(len(data)), "alice2"], files)

        print("\n== 4. 서버 재시작 후 유지 ==")
        a.close(); b.close()
        srv.terminate(); srv.wait(5)
        srv = start_server(port, tmp)
        e = login(port, "alice2", "pw1234", register=False)
        check("재시작 후 계정으로 로그인", e.token is not None)
        e.drain(); e.send("FILES lobby")
        l = e.until("FILE lobby", 2)
        check("재시작 후에도 파일 목록 유지", l is not None and "pass_wd_test.bin" in l, l)
        h, got = data_download(port, e.token, "lobby", fid)
        check("재시작 후에도 다운로드 가능", got is not None and hashlib.sha256(got).hexdigest() == sha)
        e.close()

        print("\n== 5. 동시 접속 부하 (30명 x 20메시지) ==")
        N, M = 30, 20
        clients = [login(port, f"user{i:02d}", "pw1234") for i in range(N)]
        for c in clients: c.until("JOINED lobby"); c.send("JOIN stress")
        time.sleep(0.5)
        for c in clients: c.drain(0.2)
        def talk(i):
            for k in range(M): clients[i].send(f"MSG stress u{i}-{k}")
        ths = [threading.Thread(target=talk, args=(i,)) for i in range(N)]
        [t.start() for t in ths]; [t.join() for t in ths]
        ok = True
        for c in clients:
            cnt = 0; end = time.time() + 5
            while cnt < N * M and time.time() < end:
                l = c.recv(1)
                if l and l.startswith("MSG stress "): cnt += 1
            if cnt != N * M: ok = False
        check(f"모든 클라이언트가 {N*M}개 메시지를 빠짐없이 수신", ok)
        for c in clients: c.close()

        print("\n== 6. CLI 클라이언트 ==")
        tf = os.path.join(tmp, "hello.txt"); open(tf, "w").write("cli file\n")
        dl = os.path.join(tmp, "dl"); os.makedirs(dl)
        def cli(user, script, extra=()):
            return subprocess.run([CLI, "127.0.0.1", str(port), user, "pw1234", *extra],
                                  input=script, capture_output=True, text=True, timeout=20).stdout
        out = cli("clituser", f"hi everyone\n/join lab\n/up {tf}\n/rooms\n/users\n/quit\n", ["register"])
        check("CLI: 가입/로그인", "가입 완료" in out and "로그인 성공" in out, out)
        check("CLI: 채팅 수신", "clituser: hi everyone" in out)
        import re
        m = re.search(r"업로드 성공 #(\d+)", out)
        check("CLI: 파일 업로드", m is not None, out)
        out2 = cli("cliuser2", f"/join lab\n/files\n/down {m.group(1)} {dl}\n/quit\n", ["register"])
        check("CLI: 입장 시 기존 파일 목록 표시", "hello.txt" in out2, out2)
        saved = os.path.join(dl, "hello.txt")
        check("CLI: 다른 사용자가 내려받은 내용 일치", os.path.exists(saved) and open(saved).read() == "cli file\n", out2)
        out3 = cli("cliuser2", f"/join lab\n/down {m.group(1)} {dl}\n/quit\n")
        check("CLI: 같은 이름이 있으면 덮어쓰지 않고 새 이름 사용", os.path.exists(os.path.join(dl, "1_hello.txt")), out3)
        out4 = cli("clituser", "/quit\n", ["register"])
        check("CLI: 이미 있는 아이디로 가입 시 오류 후 종료", "이미 존재" in out4, out4)
    finally:
        srv.terminate()
        try: srv.wait(5)
        except subprocess.TimeoutExpired: srv.kill()
        shutil.rmtree(tmp, ignore_errors=True)
        log = open(LOG, errors="replace").read()
        bad = [l for l in log.splitlines() if any(k in l for k in ("Sanitizer", "runtime error", "ThreadSanitizer", "ERROR:"))]
        check("서버 로그에 새니타이저/런타임 오류 없음", not bad, bad[:3])
        os.remove(LOG)
    print(f"\n================ 결과: PASS={PASS}  FAIL={FAIL} ================")
    sys.exit(1 if FAIL else 0)

main()
