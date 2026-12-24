# jetson-test

젯슨 보드로 본격적인 개발을 하기 전에, 필요한 기능과 성능을 미리 확인한 테스트를 모은 저장소입니다. 테스트마다 폴더가 하나씩 있고, 목적과 방법, 결과는 각 폴더의 README에 있습니다.

## 테스트 목록

| 폴더 | 확인한 것 | 결론 |
|---|---|---|
| [cpu_isolation](cpu_isolation) | CPU 부하가 심할 때 10ms 주기 트리거의 지연을 코어 고정과 코어 분리로 비교 | 고정만으로는 지연을 막지 못했고, 분리를 함께 적용하니 막혔음. 분리 방법(cpuset, `isolcpus`)에 따른 차이는 거의 없었음 |

앞으로 할 테스트까지 포함한 전체 목록과 진행 상황은 [TEST_PLAN.md](TEST_PLAN.md)에 있습니다.

## 내려받기

### 원하는 테스트만

**cpu_isolation**

```bash
git clone --filter=blob:none --sparse https://github.com/JunghanShin/jetson-test.git
cd jetson-test
git sparse-checkout set cpu_isolation
```

이미 받은 폴더에 다른 테스트를 추가하려면 `jetson-test` 안에서 실행합니다.

```bash
git sparse-checkout add <폴더 이름>
```

### 전체

```bash
git clone https://github.com/JunghanShin/jetson-test.git
```

받은 뒤 빌드와 실행 방법은 각 폴더의 README를 봅니다.
