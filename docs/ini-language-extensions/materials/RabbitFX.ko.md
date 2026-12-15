# XXMI 내장 RabbitFX 호환 계층 시험판

기존 XXMI x64 설치본에서 사용합니다. DLL에 ZZMI, WWMI, EFMI 기본 재질 프로필이 포함되어 있습니다. 지원하는 모드는 원본 INI를 그대로 사용합니다. Python 실행이나 프로필 파일 복사가 필요하지 않습니다.

## 적용

1. 게임을 종료하고 기존 d3d11.dll과 설정 파일을 별도로 보관합니다.
2. 기존 XXMI 설치본의 d3d11.dll을 이 패키지의 파일로 교체합니다. 기존 d3dx.ini, Core와 의존 DLL은 유지합니다.
3. 기존 RabbitFX를 설치한 상태에서도 시험할 수 있습니다. 모드 INI는 그대로 둡니다.
4. 게임을 실행합니다. 모드 또는 설정 변경 후 F10으로 설정을 다시 불러오면 호환성을 다시 검사합니다.

## 설정

다음은 d3dx.ini의 [Rendering] 섹션에서 사용하는 기본값입니다. 기본값으로 사용할 때는 입력하지 않아도 됩니다.

```ini
[Rendering]
rabbitfx_compatibility = auto
material_profile = auto
```

| rabbitfx_compatibility | 동작 |
| --- | --- |
| auto | 지원되는 구성을 내장 Material 명령으로 변환합니다. |
| audit | 전환 가능 여부를 로그에 기록하고 기존 명령을 유지합니다. |
| off | 자동 전환을 끕니다. 직접 작성한 Material 명령은 계속 사용할 수 있습니다. |

material_profile의 기본값 auto는 활성 Core의 ZZMIv1, WWMIv1, EFMIv1 네임스페이스와 확인된 RabbitFX 배포본을 기준으로 프로필을 선택합니다. 자동으로 선택되지 않으면 ZZMI, WWMI, EFMI 중 해당 값을 지정합니다. generic은 RabbitFX가 없는 환경에서 기본 텍스처 선택 규칙을 시험할 때만 사용합니다.

기존 시험판에서 별도 설치한 같은 이름의 TextureLayout이 활성화되어 있으면 그 정의가 우선합니다. 내장 프로필로 시험하려면 해당 프로필 INI를 비활성화합니다. 변환된 모드가 그 외부 프로필을 계속 참조하고 있으면 파일을 유지합니다.

## 동작 확인

[Logging]의 log_level을 info로 설정하면 d3d11_log.txt에서 RabbitFX: 항목을 확인할 수 있습니다.

- native와 installed provider가 함께 표시되면 확인된 RabbitFX의 재질 처리를 내장 명령으로 전환한 상태입니다. 별도 메뉴나 보조 기능이 남을 수 있습니다.
- native와 virtual provider가 함께 표시되면 DLL이 필요한 RabbitFX 리소스와 명령을 제공합니다.
- direct는 연속된 리소스 참조와 SetTextures를 직접 연결한 호출 수입니다. shared는 선택 상태를 유지하는 호환 명령을 통한 텍스처 호출 수입니다. 둘 다 내장 Material을 사용합니다.
- preserving original commands가 표시되면 해당 구성에서 자동 전환을 생략했습니다. 원래 RabbitFX가 없는 경우 지원하지 않는 참조가 해결되지 않습니다.

## 성능 비교

DX12와 Vulkan에서는 그리기 명령을 실행할 때 바인딩된 컷아웃, 발광, 색상 변경 및 샘플 교체 조합에 맞는 셰이더를 선택합니다. 일반 텍스처 교체만 사용하는 경우 내장 효과를 추가하지 않습니다. 별도 모드의 ShaderRegex는 기존 조건에 따라 적용됩니다. 효과 조합을 처음 사용할 때 셰이더와 파이프라인을 컴파일할 수 있습니다. Vulkan에서는 준비가 끝날 때까지 원본 셰이더로 표시될 수 있습니다.

기존 RabbitFX를 활성화한 상태에서 같은 DLL의 `rabbitfx_compatibility = off`와 `auto`를 비교합니다. 같은 장소와 캐릭터에서 각 효과가 한 번 이상 표시된 뒤 측정합니다. 기존 RabbitFX가 없는 상태에서 `off`를 사용하면 일부 모드의 재질 명령이 실행되지 않아 비교 조건이 달라집니다.

`[Logging]`에서 `spike_log_threshold = 1000`, `spike_log_relative = 0`, `spike_log_command_detail = 0`을 설정하면 `d3d11_spike_log.txt`에 5초 단위 요약이 기록됩니다. 성능 측정 중에는 `log_level = disabled`로 설정하고 `[Hunting]`에서 해당 API의 `vk_dump_hashes` 또는 `dx12_dump_hashes`를 0으로 유지합니다. 게임을 다시 실행하면 로그가 초기화되므로 실행별로 보관합니다.

## 지원 범위

SetTextures, WWMI의 SetTexturesDX12, EFMI의 SetTexturesVulkan, Run, ColorShift와 관련 초기화 명령을 지원합니다. 조건문, 다른 명령 목록과 같은 네임스페이스의 별도 파일에서 선택한 텍스처를 사용할 수 있습니다. 발광, 컷아웃, 마스크 색상 변경의 결과는 셰이더 구조와 출력 대상에 따라 달라질 수 있습니다.

검토한 배포본은 ZZMI 7.9와 7.10, WWMI 8.5와 DX11+DX12 패키지, EFMI 2.8과 Vulkan 패키지입니다. 설치된 RabbitFX 본체의 파일 내용으로 배포본을 구분합니다. 본체를 수정했거나 다른 버전이거나 여러 파일이 같은 RabbitFX 네임스페이스를 정의하면 기존 명령을 유지합니다.

ERun, 전용 FXBuffer, 별도 메뉴와 예외 목록에 의존하는 구성에는 기존 RabbitFX가 필요할 수 있습니다. 관련 모드가 셰이더와 상태를 공유하므로 지원하지 않는 참조 하나로 전체 RabbitFX 전환을 생략할 수 있습니다. 모드별로 강제 전환하지 않습니다.

원본 INI가 없는 텍스처를 참조하거나 게임 업데이트로 셰이더 구조가 달라지면 자동 전환만으로 복구되지 않습니다. 자동 전환 로그는 게임 화면의 동일성을 보장하지 않습니다. 특히 의상 변경, 그림자, 외곽선, 발광, 투명 재질과 전투 효과를 원래 구성과 비교합니다.

## 복구

기존 RabbitFX가 설치된 경우 rabbitfx_compatibility를 off로 설정하고 게임을 다시 시작하면 기존 실행 경로를 비교할 수 있습니다. 시험판 전체를 되돌리려면 게임 종료 후 백업한 DLL과 설정을 복원합니다.
