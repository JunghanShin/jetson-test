// ============================================================================
// run_test.cpp : 테스트 케이스(A, B, C, D, E)별로 stress 와 trigger 를 실행하고,
//                10ms 마다의 예정/실제 시각과 CPU 사용량을 실시간으로 보여준 뒤 최종 분석을 출력한다.
//
// 사용법:  ./run_test <단계> <측정 초>   (trigger, stress 와 같은 폴더에서 실행)
//   예)    ./run_test A 10          -> 부하 없음
//          sudo ./run_test B 10    -> 부하 있음 (개수는 main 의 threads)
// 결과:    result_<단계>_<부하 수>_<측정 초>s_<트리거 번호>.txt  에 지연(ms)이 한 줄에 하나씩 저장된다
//
//   단계   부하   트리거 2개
//    A     없음   고정 안 함        기준값
//    B     있음   고정 안 함        문제 재현
//    C     있음   6, 7번에 고정     고정만으로 충분한가?
//    D     있음   6, 7번에 고정     C 와 같고 + 6, 7번 코어를 분리(isolation)
//    E     있음   6, 7번에 고정     D 와 같지만 cpuset 대신 부팅 옵션(isolcpus)으로 분리
//
// 읽는 순서: test_A -> test_B -> test_C -> test_D -> test_E 를 먼저 보고, 모르는 함수가 나오면 위로 올라가서 보세요.
// ============================================================================
#include <fcntl.h>      // open, O_NONBLOCK : 파일 열기, 옵션
#include <sched.h>      // sched_setaffinity : 코어 고정
#include <signal.h>     // kill          : 다른 프로그램에 종료 신호 보내기
#include <sys/resource.h>  // setpriority : 우선순위(nice) 바꾸기
#include <sys/stat.h>   // mkdir         : 폴더 만들기
#include <sys/wait.h>   // waitpid       : 자식 프로그램이 끝날 때까지 기다리기
#include <unistd.h>     // fork, exec, sleep
#include <algorithm>    // std::sort
#include <cstdio>       // printf
#include <cstdlib>      // atoi
#include <fstream>      // std::ifstream, ofstream : 파일 읽기, 쓰기
#include <string>       // std::string   : 글자
#include <vector>       // std::vector   : 배열

// ---- 시험 조건. 바꿔보고 싶은 값은 여기 모았습니다 ----
const int    TRIGGER_CPUS[2]  = {6, 7};  // 트리거 전용으로 쓸 코어
const int    INTERVAL_MS      = 10;      // 트리거 간격
const double LIMIT_MS         = 1.0;     // 합격 기준: 최대 지연이 이 값 이하. 넘으면 로그에 빨간색으로 표시
// nice : 우선순위 값. -20(가장 높음) ~ 19(가장 낮음), 보통 프로그램은 0. 0 보다 낮추려면 sudo 가 필요하다
const int    STRESS_NICE      = -10;     // 부하: 트리거보다 높여서 CPU 를 먼저 가져가게 한다
const int    TRIGGER_NICE     = 10;       // 트리거: 보통 우선순위
const double FULL_LOAD_PERCENT = 95.0;   // 코어 사용률이 이 값 이상이면 "꽉 찼다"고 본다
const double EMPTY_PERCENT     = 5.0;    // 코어 사용률이 이 값 이하이면 "비었다"고 본다 (커널이 조금은 쓴다)
const int    NO_PIN           = -1;      // "코어를 고정하지 않음"을 뜻하는 약속된 값

// cgroup : 프로그램들을 그룹으로 묶어 자원을 나눠주는 커널 기능. 폴더와 파일처럼 다룬다.
//          폴더를 만들면 그룹이 생기고, 그 안의 파일에 값을 쓰면 설정이 바뀐다
const std::string CGROUP_ROOT = "/sys/fs/cgroup";                 // 시스템 전체 그룹
const std::string ISO_GROUP   = CGROUP_ROOT + "/cpu_iso_test";    // 전용 코어를 가질 우리 그룹

// 파일에 글자를 쓴다. 터미널의  echo 값 > 파일  과 같다. 성공하면 true
bool write_file(std::string path, std::string text) {
    std::ofstream file(path);
    file << text;
    file.flush();                          // 바로 내보내야 커널이 거부했는지 알 수 있다
    if (!file.good()) { perror(path.c_str()); return false; }
    return true;
}

// 파일의 첫 줄을 읽는다
std::string read_file(std::string path) {
    std::ifstream file(path);
    std::string line;
    std::getline(file, line);
    return line;
}

// 이 프로그램을 cpu 번 코어에서만 돌게 한다. 성공하면 true
bool pin_to_cpu(int cpu) {
    cpu_set_t set;         // 코어 목록 (코어마다 체크박스가 있다고 생각하면 됨)
    CPU_ZERO(&set);        // 전부 해제
    CPU_SET(cpu, &set);    // cpu 번만 체크
    return sched_setaffinity(0, sizeof(set), &set) == 0;   // 첫 인자 0 : 나 자신
}

// 다른 프로그램을 실행하고, 그 프로그램의 번호(pid)를 돌려준다. 끝날 때까지 기다리지는 않는다.
//   args   : 실행할 명령. 예) {"./trigger", "10", "5"}
//   cpu    : 고정할 코어 번호. NO_PIN 이면 고정 안 함
//   nice_value : 우선순위. 작을수록 높다
//   isolated : true 면 분리된 코어 그룹(ISO_GROUP) 안에서 실행한다
//   output : 화면에 나올 내용을 대신 보낼 곳 (열린 파일이나 파이프의 번호)
pid_t start_program(std::vector<std::string> args, int cpu, int nice_value, bool isolated, int output) {
    // fork : 지금 이 프로그램을 똑같이 복제한다. 이 줄 다음부터는 둘이 동시에 실행된다.
    //        원본(부모)은 복제본의 번호를, 복제본(자식)은 0 을 받으므로 if 로 구분한다.
    pid_t pid = fork();
    if (pid < 0) { perror("fork 실패"); exit(1); }
    if (pid > 0) return pid;               // 부모는 여기서 돌아간다

    // ---- 여기부터는 자식만 실행한다 ----
    // 분리된 그룹으로 들어간다. cgroup.procs 에 0 을 쓰면 "나 자신을 이 그룹에 넣어라"라는 뜻.
    // 6, 7번은 이 그룹만 쓸 수 있으므로, 코어를 고정하기 전에 먼저 들어가야 한다
    if (isolated && !write_file(ISO_GROUP + "/cgroup.procs", "0")) _exit(1);

    // 코어 고정은 exec 뒤에도 유지된다. 그래서 trigger 는 자기가 고정됐는지 몰라도 된다
    if (cpu != NO_PIN && !pin_to_cpu(cpu)) { perror("코어 고정 실패"); _exit(1); }

    // 우선순위도 코어 고정처럼 exec 뒤에 유지되고, stress 가 만드는 스레드들도 모두 물려받는다.
    // PRIO_PROCESS 와 0 : "나 자신"의 우선순위를 바꾸라는 뜻
    if (setpriority(PRIO_PROCESS, 0, nice_value) != 0) { perror("우선순위 설정 실패"); _exit(1); }

    // 화면으로 나갈 출력을 output 으로 돌린다. STDOUT_FILENO : "화면 출력"의 번호(1)
    if (dup2(output, STDOUT_FILENO) < 0) { perror("출력 연결 실패"); _exit(1); }

    // execv 는 글자 주소의 배열을 원하고, 끝을 알리는 nullptr 가 마지막에 있어야 한다
    std::vector<char*> argv;
    for (std::string& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);

    execv(argv[0], argv.data());           // 자식이 통째로 trigger 나 stress 로 바뀐다
    perror(argv[0]);                       // 성공하면 여기로 돌아오지 않는다. 왔다면 실패한 것
    _exit(1);
}

// 프로그램이 끝날 때까지 기다린다. 정상 종료했으면 true
bool wait_program(pid_t pid) {
    int status;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// ---- 화면 색 ----
// 터미널은 "\033[31m" 같은 특수 글자를 받으면 그 뒤의 글자색을 바꾼다. "\033[0m" 은 원래 색으로
const std::string RED = "\033[1;31m", GREEN = "\033[1;32m", CYAN = "\033[36m";

// 글자에 색을 입힌다. 출력을 파일로 저장할 때(> log.txt)는 특수 글자가 섞이지 않게 그대로 둔다
std::string paint(std::string text, std::string color) {
    if (!isatty(STDOUT_FILENO)) return text;      // isatty : 화면(터미널)으로 나가는 중인가?
    return color + text + "\033[0m";
}

// 트리거가 한 번 울린 기록
struct Tick {
    std::string planned;           // 찍혀야 했던 시각. 예) "10:38:21.010000"
    std::string actual;            // 실제로 찍힌 시각
    double delay;                  // 차이 (ms)
};

// 트리거 하나에 대한 모든 정보
struct Trigger {
    pid_t pid;                     // 프로그램 번호
    int pipe;                      // trigger 가 출력한 글자가 나오는 통로
    std::string name;              // 로그에 표시할 이름. 예) "CPU6"
    std::string filename;          // 지연값을 저장할 파일
    std::string text;              // 통로에서 읽었지만 아직 한 줄이 완성되지 않은 글자
    std::vector<Tick> ticks;       // 지금까지 받은 기록
};

// ============================================================================
// 아래 함수들은 모든 테스트 케이스가 함께 쓰는 도구
// ============================================================================

// 코어 하나가 부팅 후 지금까지 쓴 시간. 단위는 커널이 정한 "틱"이고, 비율만 쓰므로 몰라도 된다
struct CpuTime {
    long long busy;     // 일한 시간
    long long total;    // 일한 시간 + 쉰 시간
};

// /proc/stat 에서 코어별 시간을 읽는다. 커널이 보여주는 가상 파일이며 이렇게 생겼다
//   cpu  1234 ...                 <- 전체 합계 (건너뜀)
//   cpu0 user nice system idle iowait irq softirq ...
std::vector<CpuTime> read_cpu_times() {
    std::vector<CpuTime> times;
    std::ifstream file("/proc/stat");
    std::string line;
    std::getline(file, line);                          // 첫 줄(전체 합계)은 버린다
    while (std::getline(file, line)) {
        int cpu;
        long long user, nice, system, idle, iowait, irq, softirq;
        // sscanf : 글자에서 정해진 모양대로 값을 꺼낸다. 8개를 다 못 꺼내면 cpu 줄이 끝난 것
        if (sscanf(line.c_str(), "cpu%d %lld %lld %lld %lld %lld %lld %lld",
                   &cpu, &user, &nice, &system, &idle, &iowait, &irq, &softirq) != 8) break;
        long long busy = user + nice + system + irq + softirq;
        times.push_back({busy, busy + idle + iowait});
    }
    return times;
}

// cpu 가 트리거 전용 코어(6, 7번)인가?
bool is_trigger_cpu(int cpu) {
    return cpu == TRIGGER_CPUS[0] || cpu == TRIGGER_CPUS[1];
}

// 두 시점 사이의 코어별 사용률(%)을 계산한다
std::vector<double> cpu_percents(std::vector<CpuTime> before, std::vector<CpuTime> after) {
    std::vector<double> percents;
    for (size_t i = 0; i < before.size(); i++) {
        long long busy  = after[i].busy  - before[i].busy;     // 그 사이에 늘어난 만큼이 쓴 시간
        long long total = after[i].total - before[i].total;
        percents.push_back(total > 0 ? 100.0 * busy / total : 0.0);
    }
    return percents;
}

// 코어별 사용률을 한 줄로 출력한다. 분리된 코어는 [ ] 로 표시한다
void print_cpus(std::string title, std::vector<double> percents, bool isolated) {
    std::string line = title;
    for (size_t i = 0; i < percents.size(); i++) {
        char text[32];
        bool boxed = isolated && is_trigger_cpu(i);
        snprintf(text, sizeof(text), boxed ? " [%zu:%3.0f%%]" : " %zu:%3.0f%%", i, percents[i]);
        line += text;
    }
    printf("%s\n", paint(line, CYAN).c_str());
    fflush(stdout);
}

// 트리거를 켜기 전에, 부하가 기대한 대로 걸렸는지 1초 동안 확인한다.
//   isolated 가 false : 모든 코어가 꽉 차야 한다
//   isolated 가 true  : 6, 7번은 비어 있고 나머지는 꽉 차야 한다. 6, 7번이 비어 있다는 것이
//                       "부하가 분리된 코어에 못 들어갔다"는 직접 증거다
bool check_load(bool isolated) {
    std::vector<CpuTime> before = read_cpu_times();
    sleep(1);
    std::vector<double> percents = cpu_percents(before, read_cpu_times());
    print_cpus("[부하 확인]", percents, isolated);

    for (size_t i = 0; i < percents.size(); i++) {
        if (isolated && is_trigger_cpu(i)) {
            if (percents[i] > EMPTY_PERCENT) return false;
        } else {
            if (percents[i] < FULL_LOAD_PERCENT) return false;
        }
    }
    return true;
}

// 부하를 시작하고, 기대한 대로 걸렸는지 확인한다. 아니면 시험할 의미가 없으므로 끝낸다.
// isolated = false : 안 적으면 false 로 본다는 뜻. 그래서 B, C 는 적지 않아도 된다
// 우선순위를 트리거보다 높여서(STRESS_NICE) 같은 코어에서 만나면 부하가 CPU 를 먼저 가져간다.
// 부하는 어떤 케이스에서도 코어를 고정하지 않는다. 고정하면 6, 7번에 안 들어가는 게 당연해진다.
pid_t start_stress(int threads, int seconds, bool isolated = false) {
    // 측정보다 먼저 끝나지 않게 10초 넉넉히 준다.  /dev/null : 내용을 버리는 특수 파일
    int null_file = open("/dev/null", O_WRONLY | O_CLOEXEC);
    pid_t pid = start_program({"./stress", std::to_string(threads), std::to_string(seconds + 10)},
                              NO_PIN, STRESS_NICE, false, null_file);   // 부하는 분리된 그룹에 넣지 않는다
    close(null_file);              // 자식이 따로 갖고 있으므로 우리 쪽은 닫는다
    sleep(1);                      // 부하가 모든 코어로 퍼질 시간
    if (!check_load(isolated)) {
        fprintf(stderr, "부하가 기대한 대로 걸리지 않아 시험을 멈춥니다 (코어 사용률 확인)\n");
        kill(pid, SIGTERM);
        waitpid(pid, nullptr, 0);
        exit(1);                   // 프로그램 전체를 실패로 끝낸다
    }
    return pid;
}

// 부하를 끝낸다. 측정 도중 이미 죽어 있었다면 "부하 없는 시험"이 된 것이므로 false
bool stop_stress(pid_t pid) {
    // WNOHANG : 기다리지 않고 상태만 확인. 0 이면 아직 살아 있다는 뜻
    if (waitpid(pid, nullptr, WNOHANG) != 0) {
        fprintf(stderr, "부하가 측정 중에 종료됨\n");
        return false;
    }
    kill(pid, SIGTERM);            // 종료 신호를 보내고
    waitpid(pid, nullptr, 0);      // 완전히 끝날 때까지 기다린다
    return true;
}

// 트리거 하나를 시작한다. 지연값은 파이프로 받아서 화면에도 보여주고 filename 에도 저장한다
Trigger start_trigger(int seconds, int cpu, std::string filename, bool isolated = false) {
    // pipe : 두 프로그램을 잇는 통로. ends[1] 에 쓴 글자가 ends[0] 으로 나온다. (터미널의 | 와 같다)
    // O_CLOEXEC : 다른 프로그램으로 바뀔 때 자동으로 닫혀서, 상관없는 프로그램이 물려받지 않는다
    int ends[2];
    if (pipe2(ends, O_CLOEXEC) != 0) { perror("파이프 만들기 실패"); exit(1); }

    Trigger t;
    t.pid = start_program({"./trigger", std::to_string(INTERVAL_MS), std::to_string(seconds)},
                          cpu, TRIGGER_NICE, isolated, ends[1]);
    close(ends[1]);                            // 쓰는 쪽은 trigger 만 갖는다. 그래야 끝난 것을 알 수 있다
    fcntl(ends[0], F_SETFL, O_NONBLOCK);       // 읽을 것이 없으면 기다리지 말고 바로 돌아오게 한다
    t.pipe     = ends[0];
    t.name     = cpu == NO_PIN ? "고정안함" : "CPU" + std::to_string(cpu);
    t.filename = filename;
    return t;
}

// 트리거가 보낸 기록을 있는 만큼 읽어 t.ticks 에 추가한다. 트리거가 아직 실행 중이면 true
// Trigger& t : 복사본이 아니라 원본을 받아서 직접 고친다는 뜻
bool read_ticks(Trigger& t) {
    char buffer[4096];
    ssize_t n;
    while ((n = read(t.pipe, buffer, sizeof(buffer))) > 0) t.text.append(buffer, n);

    size_t end;                                          // 줄바꿈 위치
    while ((end = t.text.find('\n')) != std::string::npos) {
        char planned[32], actual[32];
        double delay;
        // 빈칸으로 나뉜 세 값을 꺼낸다. %31s : 글자 최대 31개,  %lf : 소수점 숫자
        if (sscanf(t.text.c_str(), "%31s %31s %lf", planned, actual, &delay) == 3) {
            t.ticks.push_back({planned, actual, delay});
        }
        t.text.erase(0, end + 1);                        // 읽은 줄은 지운다
    }
    return n != 0;                                       // 0 : 통로가 닫힘 = 트리거가 끝남
}

// 기록 하나를 한 줄로 출력한다. 차이가 기준을 넘었으면 차이만 빨간색으로 표시한다
void print_tick(const Trigger& t, const Tick& tick) {
    char delay[32];
    snprintf(delay, sizeof(delay), "%8.3f ms", tick.delay);
    printf("%s | 예정 %s | 실제 %s | 차이 %s\n", t.name.c_str(), tick.planned.c_str(), tick.actual.c_str(),
           tick.delay > LIMIT_MS ? paint(delay, RED).c_str() : delay);
}

// 측정이 끝날 때까지 로그를 보여준다. 정상적으로 끝나면 true
//   average : 측정하는 동안의 코어별 평균 사용률을 여기에 담아 돌려준다
bool watch_triggers(Trigger& t1, Trigger& t2, bool isolated, std::vector<double>& average) {
    std::vector<CpuTime> first = read_cpu_times();       // 측정 시작 시점
    std::vector<CpuTime> last  = first;                  // 마지막으로 사용량을 출력한 시점
    size_t row = 0;                                      // 지금까지 출력한 횟수
    const size_t rows_per_second = 1000 / INTERVAL_MS;   // 10ms 간격이면 1초에 100번

    bool running = true;
    while (running) {
        // 0.1초마다 모아서 출력한다. 더 자주 깨어나면 run_test 자신이 측정을 방해한다
        usleep(100000);
        bool running1 = read_ticks(t1);
        bool running2 = read_ticks(t2);
        running = running1 || running2;

        while (row < t1.ticks.size() && row < t2.ticks.size()) {
            print_tick(t1, t1.ticks[row]);
            print_tick(t2, t2.ticks[row]);
            row++;
            if (row % rows_per_second == 0) {            // 1초마다 CPU 사용량
                std::vector<CpuTime> now = read_cpu_times();
                print_cpus("[CPU 사용량]", cpu_percents(last, now), isolated);
                last = now;
            }
        }
        fflush(stdout);
    }
    average = cpu_percents(first, read_cpu_times());
    close(t1.pipe);
    close(t2.pipe);
    bool ok1 = wait_program(t1.pid);
    bool ok2 = wait_program(t2.pid);
    return ok1 && ok2;
}

// 지연값을 파일에 한 줄에 하나씩 저장한다
bool save_delays(const Trigger& t) {
    FILE* file = fopen(t.filename.c_str(), "w");
    if (file == nullptr) { perror(t.filename.c_str()); return false; }
    for (const Tick& tick : t.ticks) fprintf(file, "%.3f\n", tick.delay);
    return fclose(file) == 0;
}

// 트리거 하나의 분석 결과를 출력한다. 합격이면 true
bool analyze(const Trigger& t) {
    std::vector<double> sorted;                // 지연만 따로 모아서 정렬한다 (원본 순서는 그대로)
    for (const Tick& tick : t.ticks) sorted.push_back(tick.delay);
    if (sorted.empty()) { printf("%s: 측정값이 없음\n", t.name.c_str()); return false; }

    // 막 실행된 직후에만 밀렸는지, 계속 밀렸는지 구분하려고 첫 1초와 그 이후를 따로 센다
    const size_t first_second = 1000 / INTERVAL_MS;
    int over_first = 0, over_later = 0;
    for (size_t i = 0; i < t.ticks.size(); i++) {
        if (t.ticks[i].delay > LIMIT_MS) {
            if (i < first_second) over_first++;
            else                  over_later++;
        }
    }

    // 작은 순으로 줄 세우면 가운데가 p50, 99% 위치가 p99, 맨 뒤가 최대값
    std::sort(sorted.begin(), sorted.end());
    size_t n = sorted.size();
    bool pass = sorted[n - 1] <= LIMIT_MS;
    printf("%s  %zu회 | p50 %.3f  p99 %.3f  최대 %.3f ms | %.1fms 초과: 첫 1초 %d회, 이후 %d회 | %s\n",
           t.name.c_str(), n, sorted[n / 2], sorted[n * 99 / 100], sorted[n - 1],
           LIMIT_MS, over_first, over_later, (pass ? paint("Success", GREEN) : paint("Fail", RED)).c_str());
    return pass;
}

// 지연값을 저장하고 최종 분석을 출력한다. ok 가 false 면 측정 자체가 잘못된 것
bool report(bool ok, const Trigger& t1, const Trigger& t2, std::vector<double> average, bool isolated) {
    if (!ok) { fprintf(stderr, "시험 실패: 결과를 사용하지 마세요\n"); return false; }
    if (!save_delays(t1) || !save_delays(t2)) return false;

    printf("\n================ 최종 분석 ================\n");
    print_cpus("평균 CPU 사용량:", average, isolated);
    bool pass1 = analyze(t1);
    bool pass2 = analyze(t2);
    printf("저장: %s, %s\n", t1.filename.c_str(), t2.filename.c_str());
    printf("최종 판정: %s\n", (pass1 && pass2 ? paint("Success", GREEN) : paint("Fail", RED)).c_str());
    return true;
}

// ---- 코어 분리 (D 에서만 사용) ----
bool g_group_made       = false;   // 우리 그룹을 만들었는가 (그렇다면 지워야 한다)
std::string g_original_cpus;       // 분리하기 전에 시스템이 쓸 수 있던 코어
bool g_cpuset_turned_on = false;   // cpuset 기능을 우리가 켰는가 (그렇다면 끌 책임도 우리에게 있다)

// 분리를 풀고 원래대로 되돌린다. 우리가 실제로 바꾼 것만 되돌리고, 여러 번 불러도 안전하다
void isolate_off() {
    if (!g_group_made && !g_cpuset_turned_on) return;
    // 그룹 폴더를 지우면 커널이 6, 7번을 시스템에 돌려준다
    if (g_group_made && rmdir(ISO_GROUP.c_str()) != 0) perror("분리 해제 실패 (재부팅하면 풀립니다)");
    g_group_made = false;
    if (g_cpuset_turned_on) write_file(CGROUP_ROOT + "/cgroup.subtree_control", "-cpuset");
    g_cpuset_turned_on = false;

    // 커널은 코어를 조금 늦게 돌려준다. 원래 목록으로 돌아올 때까지 최대 2초 확인한다
    std::string cpus;
    for (int i = 0; i < 20; i++) {
        cpus = read_file(CGROUP_ROOT + "/cpuset.cpus.effective");
        if (cpus == g_original_cpus) break;
        usleep(100000);
    }
    printf("[분리 해제] 시스템이 쓸 수 있는 코어: %s\n", cpus.c_str());
    if (cpus != g_original_cpus) fprintf(stderr, "코어가 원래대로(%s) 돌아오지 않았습니다\n", g_original_cpus.c_str());
}

// Ctrl+C 를 받았을 때 부르는 함수. 아무 일도 안 하지만, 이게 없으면 run_test 가 그 자리에서 죽어
// 분리를 되돌리지 못한다. trigger 와 stress 는 Ctrl+C 로 죽고, run_test 는 남아서 정리한다
void on_ctrl_c(int) {}

// 6, 7번 코어를 시스템에서 떼어내 우리 그룹만 쓰게 한다. 성공하면 true
bool isolate_on() {
    signal(SIGINT, on_ctrl_c);     // SIGINT : Ctrl+C
    signal(SIGHUP, on_ctrl_c);     // SIGHUP : 터미널 창이 닫힘
    atexit(isolate_off);           // exit() 로 중간에 끝나도 isolate_off 를 부르도록 예약

    rmdir(ISO_GROUP.c_str());      // 지난번에 비정상 종료해서 남은 그룹이 있으면 지운다 (없으면 그냥 실패)
    g_original_cpus = read_file(CGROUP_ROOT + "/cpuset.cpus.effective");

    // 1) 하위 그룹에서 cpuset(코어 나누기) 기능을 쓸 수 있게 켠다. 이미 켜져 있으면 건드리지 않는다
    //    npos : find 가 "못 찾음"을 알리는 값
    std::string control = CGROUP_ROOT + "/cgroup.subtree_control";
    if (read_file(control).find("cpuset") == std::string::npos) {
        if (!write_file(control, "+cpuset")) {
            // VS Code 의 C++ 확장(cpptools)이 켜져 있으면 커널이 거부한다 (코어 배정을 바꿀 수 없는 스레드를 쓰기 때문)
            fprintf(stderr, "VS Code 의 cpptools 때문일 수 있습니다. 이렇게 다시 실행하세요:\n"
                            "  sudo pkill cpptools; sudo ./run_test D <측정 초>\n");
            return false;
        }
        g_cpuset_turned_on = true;
    }

    // 2) 그룹을 만들고 6, 7번을 배정한다
    std::string cpus = std::to_string(TRIGGER_CPUS[0]) + "," + std::to_string(TRIGGER_CPUS[1]);   // "6,7"
    if (mkdir(ISO_GROUP.c_str(), 0755) != 0) { perror("그룹 만들기 실패"); return false; }
    g_group_made = true;
    if (!write_file(ISO_GROUP + "/cpuset.cpus", cpus)) return false;

    // 3) 여기가 분리의 핵심. 2)까지는 "우리는 6, 7번만 쓴다"일 뿐 남들도 6, 7번을 쓸 수 있다.
    //    partition 을 root 로 바꾸면 6, 7번이 시스템 전체 목록에서 빠져서 남들은 쓸 수 없게 된다.
    //    (여기서 root 는 관리자 계정이 아니라 "독립된 코어 묶음의 꼭대기"라는 뜻)
    if (!write_file(ISO_GROUP + "/cpuset.cpus.partition", "root")) return false;

    // 4) 커널은 설정을 받아놓고 "root invalid"(무효)로 둘 수도 있으므로 다시 읽어 확인한다
    std::string state = read_file(ISO_GROUP + "/cpuset.cpus.partition");
    if (state != "root") { fprintf(stderr, "분리가 적용되지 않음: %s\n", state.c_str()); return false; }

    printf("[분리] %s번 코어. 시스템이 쓸 수 있는 코어: %s\n", cpus.c_str(),
           read_file(CGROUP_ROOT + "/cpuset.cpus.effective").c_str());
    fflush(stdout);
    return true;
}

// ============================================================================
// 테스트 케이스. 케이스 하나가 함수 하나이고, 위에서 아래로 읽으면 그대로 시험 순서다.
// 측정이 제대로 됐으면 true (합격이라는 뜻이 아님)
// ============================================================================

// A : 부하 없음, 트리거 고정 안 함  -> 비교할 기준값
bool test_A(int seconds) {
    printf("[A] 부하 없음, 트리거 고정 안 함, %d초 측정\n", seconds);
    fflush(stdout);                // 모아두지 말고 바로 화면에 표시
    std::string file1 = "result_A_0_" + std::to_string(seconds) + "s_1.txt";
    std::string file2 = "result_A_0_" + std::to_string(seconds) + "s_2.txt";

    Trigger trigger1 = start_trigger(seconds, NO_PIN, file1);
    Trigger trigger2 = start_trigger(seconds, NO_PIN, file2);

    std::vector<double> average;
    bool ok = watch_triggers(trigger1, trigger2, false, average);

    return report(ok, trigger1, trigger2, average, false);
}

// B : 부하 있음, 트리거 고정 안 함  -> 부하 때문에 지연이 생기는가?
bool test_B(int seconds, int threads) {
    printf("[B] 부하 %d개, 트리거 고정 안 함, %d초 측정\n", threads, seconds);
    fflush(stdout);
    std::string file1 = "result_B_" + std::to_string(threads) + "_" + std::to_string(seconds) + "s_1.txt";   // 예) result_B_24_30s_1.txt
    std::string file2 = "result_B_" + std::to_string(threads) + "_" + std::to_string(seconds) + "s_2.txt";

    pid_t stress   = start_stress(threads, seconds);
    Trigger trigger1 = start_trigger(seconds, NO_PIN, file1);
    Trigger trigger2 = start_trigger(seconds, NO_PIN, file2);

    std::vector<double> average;
    bool ok = watch_triggers(trigger1, trigger2, false, average);
    bool stress_ok = stop_stress(stress);

    return report(ok && stress_ok, trigger1, trigger2, average, false);
}

// C : 부하 있음, 트리거를 6, 7번에 고정  -> 고정만으로 지연을 막을 수 있는가?
//     B 와 다른 점은 start_trigger 에 넘기는 코어 번호뿐이다
bool test_C(int seconds, int threads) {
    printf("[C] 부하 %d개, 트리거를 %d, %d번 코어에 고정, %d초 측정\n",
           threads, TRIGGER_CPUS[0], TRIGGER_CPUS[1], seconds);
    fflush(stdout);
    std::string file1 = "result_C_" + std::to_string(threads) + "_" + std::to_string(seconds) + "s_1.txt";
    std::string file2 = "result_C_" + std::to_string(threads) + "_" + std::to_string(seconds) + "s_2.txt";

    pid_t stress   = start_stress(threads, seconds);
    Trigger trigger1 = start_trigger(seconds, TRIGGER_CPUS[0], file1);
    Trigger trigger2 = start_trigger(seconds, TRIGGER_CPUS[1], file2);

    std::vector<double> average;
    bool ok = watch_triggers(trigger1, trigger2, false, average);
    bool stress_ok = stop_stress(stress);

    return report(ok && stress_ok, trigger1, trigger2, average, false);
}

// D : C 와 같은 조건 + 6, 7번 코어 분리  -> 우선순위가 더 높은 부하도 막을 수 있는가?
//     C 와 다른 점은 isolate_on / isolate_off 와, 트리거를 분리된 그룹에 넣는 것(true)이다.
//     부하에는 "6, 7번을 쓰지 마라"고 하지 않는다. 커널이 막는지를 보는 시험이기 때문이다
bool test_D(int seconds, int threads) {
    printf("[D] 부하 %d개, 트리거를 %d, %d번 코어에 고정 + 코어 분리, %d초 측정\n",
           threads, TRIGGER_CPUS[0], TRIGGER_CPUS[1], seconds);
    fflush(stdout);
    std::string file1 = "result_D_" + std::to_string(threads) + "_" + std::to_string(seconds) + "s_1.txt";
    std::string file2 = "result_D_" + std::to_string(threads) + "_" + std::to_string(seconds) + "s_2.txt";

    if (!isolate_on()) return false;        // 실패하면 atexit 로 예약한 isolate_off 가 정리한다

    pid_t stress   = start_stress(threads, seconds, true);
    Trigger trigger1 = start_trigger(seconds, TRIGGER_CPUS[0], file1, true);
    Trigger trigger2 = start_trigger(seconds, TRIGGER_CPUS[1], file2, true);

    std::vector<double> average;
    bool ok = watch_triggers(trigger1, trigger2, true, average);
    bool stress_ok = stop_stress(stress);

    isolate_off();                          // 그룹 안의 트리거가 모두 끝난 뒤에만 지울 수 있다
    return report(ok && stress_ok, trigger1, trigger2, average, true);
}

// 부팅 옵션 isolcpus 로 분리된 코어 목록. 없으면 빈 글자, 6, 7번이면 "6-7"
std::string boot_isolated_cpus() {
    return read_file("/sys/devices/system/cpu/isolated");
}

// 케이스에 맞는 부팅 상태인지 확인한다. 맞으면 true
//   E 는 isolcpus 가 켜져 있어야 하고, 나머지는 꺼져 있어야 한다. 섞이면 무엇 때문에 나온 결과인지 알 수 없다
bool check_boot(std::string name) {
    std::string now  = boot_isolated_cpus();
    std::string cpu1 = std::to_string(TRIGGER_CPUS[0]), cpu2 = std::to_string(TRIGGER_CPUS[1]);
    // 커널은 이어진 번호를 "6-7", 떨어진 번호를 "4,7" 처럼 적는다
    std::string need = cpu1 + (TRIGGER_CPUS[1] == TRIGGER_CPUS[0] + 1 ? "-" : ",") + cpu2;

    if (name == "E" && now != need) {
        fprintf(stderr, "E 는 부팅 옵션 isolcpus=%s,%s 가 필요합니다 (지금 분리된 코어: %s). README 를 보세요\n",
                cpu1.c_str(), cpu2.c_str(), now.empty() ? "없음" : now.c_str());
        return false;
    }
    if (name != "E" && !now.empty()) {
        fprintf(stderr, "부팅 옵션 isolcpus 로 %s번이 이미 분리돼 있어 %s 를 할 수 없습니다. "
                        "옵션을 빼고 재부팅하세요\n", now.c_str(), name.c_str());
        return false;
    }
    return true;
}

// E : D 와 같은 조건, 분리 방법만 부팅 옵션(isolcpus)  -> cpuset 만큼 막을 수 있는가?
//     분리는 부팅할 때 끝났으므로 켜고 끄는 코드가 없고, 트리거를 넣을 그룹도 없다(false).
//     start_stress 의 true 는 "6, 7번이 비어 있는지 확인하라"는 뜻이다
bool test_E(int seconds, int threads) {
    printf("[E] 부하 %d개, 트리거를 %d, %d번 코어에 고정 + 부팅 때 코어 분리(isolcpus), %d초 측정\n",
           threads, TRIGGER_CPUS[0], TRIGGER_CPUS[1], seconds);
    fflush(stdout);
    std::string file1 = "result_E_" + std::to_string(threads) + "_" + std::to_string(seconds) + "s_1.txt";
    std::string file2 = "result_E_" + std::to_string(threads) + "_" + std::to_string(seconds) + "s_2.txt";

    pid_t stress   = start_stress(threads, seconds, true);
    Trigger trigger1 = start_trigger(seconds, TRIGGER_CPUS[0], file1, false);
    Trigger trigger2 = start_trigger(seconds, TRIGGER_CPUS[1], file2, false);

    std::vector<double> average;
    bool ok = watch_triggers(trigger1, trigger2, true, average);
    bool stress_ok = stop_stress(stress);

    return report(ok && stress_ok, trigger1, trigger2, average, true);
}

// ============================================================================
// main : 입력을 읽고 해당하는 테스트 케이스를 부른다
// ============================================================================
int main(int argc, char** argv) {
    if (argc != 3 || atoi(argv[2]) < 1) {
        fprintf(stderr, "사용법: %s <A|B|C|D|E> <측정 초>\n", argv[0]);
        return 1;                                        // main 이 0 을 돌려주면 성공, 1 이면 실패라는 약속
    }
    std::string name = argv[1];
    int seconds      = atoi(argv[2]);
    int cpu_count    = sysconf(_SC_NPROCESSORS_ONLN);    // 켜져 있는 코어 수 (이 보드 12, NX 8)
    int threads      = cpu_count * 2;                    // 부하 스레드 수: 코어마다 2개씩

    if (!check_boot(name)) return 1;

    // geteuid() 가 0 이면 관리자(root). 부하의 우선순위를 높이려면 관리자 권한이 필요하다
    if (name != "A" && geteuid() != 0) {
        fprintf(stderr, "부하의 우선순위를 높이려면 sudo 가 필요합니다: sudo %s %s %s\n", argv[0], argv[1], argv[2]);
        return 1;
    }

    bool ok = false;
    if      (name == "A") ok = test_A(seconds);
    else if (name == "B") ok = test_B(seconds, threads);
    else if (name == "C") ok = test_C(seconds, threads);
    else if (name == "D") ok = test_D(seconds, threads);
    else if (name == "E") ok = test_E(seconds, threads);
    else    fprintf(stderr, "없는 테스트 케이스: %s\n", argv[1]);

    return ok ? 0 : 1;                                   // ok 면 0, 아니면 1
}
