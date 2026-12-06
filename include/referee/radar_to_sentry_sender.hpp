#ifndef RADAR_INCLUDE_REFEREE_RADAR_TO_SENTRY_SENDER_HPP
#define RADAR_INCLUDE_REFEREE_RADAR_TO_SENTRY_SENDER_HPP

/**
 * @file  include/referee/radar_to_sentry_sender.hpp
 * @brief 雷达向己方哨兵点对点转发对方位置与血量
 *
 * 数据来源（信息波 TCP 8001）：
 *  - `0x0A01`（radar0，位置，单位 cm） -> `0x0301/0x0201 EnemyRobotPosition`（位置，单位 m）
 *  - `0x0A02`（radar1，血量）           -> `0x0301/0x0202 EnemyRobotHP`
 *
 * 接收方为当前己方阵营哨兵（红方 `0x0107` / 蓝方 `0x016B`）。发送复用
 * `RobotInteractionSender` 与统一 `0x0301` 发送队列，不再自行组帧或碰串口。
 */

#include <chrono>
#include <filesystem>
#include <optional>
#include <utility>

#include "include/config/config.hpp"
#include "include/radar/app/subReferee/protocol_user.hpp"
#include "include/referee/radar_command_sender.hpp"
#include "include/referee/robot_interaction_sender.hpp"
#include "librm/core/typedefs.hpp"

#ifndef RADAR_DEFAULT_LOG_DIR
#define RADAR_DEFAULT_LOG_DIR "test/logs"
#endif

namespace radar::referee {

/// 红方哨兵机器人 ID。
constexpr rm::u16 kRedSentryRobotId = 0x0107;
/// 蓝方哨兵机器人 ID。
constexpr rm::u16 kBlueSentryRobotId = 0x016B;

/**
 * @brief 维护信息波 `0x0A01/0x0A02` 状态并周期向哨兵发送 `0x0201/0x0202`
 * @tparam revision 当前裁判协议版本
 */
template <rm::device::RefereeRevision revision>
class RadarToSentrySender {
 public:
  using Protocol = rm::device::RefereeProtocol<revision>;
  using Cmd = rm::device::RefereeCmdId<revision>;
  using Clock = std::chrono::steady_clock;
  using TimePoint = Clock::time_point;

  /**
   * @brief 创建雷达->哨兵转发器
   * @param radar_command_sender 用于解析己方阵营与发送方 ID
   * @param tx_scheduler 统一发送调度器
   * @param log_root 本轮运行日志根目录
   */
  RadarToSentrySender(RadarCommandSender &radar_command_sender, RefereeTxScheduler &tx_scheduler,
                      std::filesystem::path log_root = RADAR_DEFAULT_LOG_DIR)
      : radar_command_sender_(radar_command_sender),
        interaction_sender_(tx_scheduler, [this]() { return ResolveSenderId(); }, std::move(log_root)) {}

  /**
   * @brief 缓存信息波 `0x0A01`（位置）与 `0x0A02`（血量）的最新状态
   * @param cmd_id 本次解出的命令码
   * @param protocol 当前信息波维护状态
   */
  void ProcessInfoWave(rm::u16 cmd_id, const Protocol &protocol) {
    if (cmd_id != Cmd::kRadar0 && cmd_id != Cmd::kRadar1) {
      return;
    }
    latest_info_protocol_ = protocol;
    if (cmd_id == Cmd::kRadar0) {
      radar0_seen_ = true;
    } else {
      radar1_seen_ = true;
    }
  }

  /**
   * @brief 按配置频率向哨兵发送对方位置与血量
   * @note 己方阵营未确定或未收到任何信息波数据时不发送。
   */
  void ProcessPeriodic() {
    if (!radar::config::kSentryEnemyInfoEnabled) {
      return;
    }
    const auto receiver_id = SentryReceiverId();
    if (receiver_id == 0 || (!radar0_seen_ && !radar1_seen_)) {
      return;
    }

    const auto now = Clock::now();
    if (last_send_time_.has_value() &&
        now - *last_send_time_ < std::chrono::milliseconds(radar::config::kSentryEnemyInfoSendIntervalMs)) {
      return;
    }
    last_send_time_ = now;

    if (radar0_seen_) {
      RobotInteractionContext context;
      context.name = "radar_to_sentry";
      context.decision = "enemy_position";
      interaction_sender_.Send(BuildEnemyPosition(latest_info_protocol_), receiver_id, context);
    }
    if (radar1_seen_) {
      RobotInteractionContext context;
      context.name = "radar_to_sentry";
      context.decision = "enemy_hp";
      interaction_sender_.Send(BuildEnemyHp(latest_info_protocol_), receiver_id, context);
    }
  }

  /// 是否已收到至少一帧 `0x0A01` 位置信息。
  bool radar0_seen() const { return radar0_seen_; }
  /// 是否已收到至少一帧 `0x0A02` 血量信息。
  bool radar1_seen() const { return radar1_seen_; }

 private:
  /**
   * @brief 将 `radar0` 的厘米整数坐标换算为 `EnemyRobotPosition` 的米制浮点坐标
   * @param cm 厘米坐标
   * @return 米制坐标
   */
  static rm::f32 CmToMeters(rm::u16 cm) { return static_cast<rm::f32>(cm) / 100.0f; }

  /**
   * @brief 解析本端发送方 ID（雷达机器人 ID）
   * @return 若串口状态提供有效 ID 则优先使用，否则按己方阵营回退
   */
  rm::u16 ResolveSenderId() const {
    const auto robot_id = radar_command_sender_.current_robot_id();
    if (robot_id == kRedRadarRobotId || robot_id == kBlueRadarRobotId) {
      return robot_id;
    }
    if (radar_command_sender_.ally_side() == RadarSide::kRed) {
      return kRedRadarRobotId;
    }
    if (radar_command_sender_.ally_side() == RadarSide::kBlue) {
      return kBlueRadarRobotId;
    }
    return 0;
  }

  /**
   * @brief 按己方阵营返回哨兵接收方 ID
   * @return 红方返回 `0x0107`，蓝方返回 `0x016B`，未知返回 0
   */
  rm::u16 SentryReceiverId() const {
    if (radar_command_sender_.ally_side() == RadarSide::kRed) {
      return kRedSentryRobotId;
    }
    if (radar_command_sender_.ally_side() == RadarSide::kBlue) {
      return kBlueSentryRobotId;
    }
    return 0;
  }

  /**
   * @brief 由 `radar0` 组装 `0x0201 EnemyRobotPosition`
   * @note 2027 协议下工程/空中槽位为保留位，固定填 0；旧协议保留对应角色。
   */
  rm::device::EnemyRobotPosition BuildEnemyPosition(const Protocol &protocol) const {
    rm::device::EnemyRobotPosition pos{};
    if constexpr (revision == rm::device::RefereeRevision::k2027V100) {
      pos.heavyengineer_1_x = CmToMeters(protocol.radar0.opponent_heavyengineer_position_x);
      pos.heavyengineer_1_y = CmToMeters(protocol.radar0.opponent_heavyengineer_position_y);
      pos.reserved_1_x = 0;
      pos.reserved_1_y = 0;
      pos.standard_3_x = CmToMeters(protocol.radar0.opponent_infantry_3_position_x);
      pos.standard_3_y = CmToMeters(protocol.radar0.opponent_infantry_3_position_y);
      pos.standard_4_x = CmToMeters(protocol.radar0.opponent_infantry_4_position_x);
      pos.standard_4_y = CmToMeters(protocol.radar0.opponent_infantry_4_position_y);
      pos.reserved_2_x = 0;
      pos.reserved_2_y = 0;
      pos.sentry_7_x = CmToMeters(protocol.radar0.opponent_sentry_position_x);
      pos.sentry_7_y = CmToMeters(protocol.radar0.opponent_sentry_position_y);
    } else {
      pos.heavyengineer_1_x = CmToMeters(protocol.radar0.opponent_hero_position_x);
      pos.heavyengineer_1_y = CmToMeters(protocol.radar0.opponent_hero_position_y);
      pos.reserved_1_x = CmToMeters(protocol.radar0.opponent_engineer_position_x);
      pos.reserved_1_y = CmToMeters(protocol.radar0.opponent_engineer_position_y);
      pos.standard_3_x = CmToMeters(protocol.radar0.opponent_infantry_3_position_x);
      pos.standard_3_y = CmToMeters(protocol.radar0.opponent_infantry_3_position_y);
      pos.standard_4_x = CmToMeters(protocol.radar0.opponent_infantry_4_position_x);
      pos.standard_4_y = CmToMeters(protocol.radar0.opponent_infantry_4_position_y);
      pos.reserved_2_x = CmToMeters(protocol.radar0.opponent_aerial_position_x);
      pos.reserved_2_y = CmToMeters(protocol.radar0.opponent_aerial_position_y);
      pos.sentry_7_x = CmToMeters(protocol.radar0.opponent_sentry_position_x);
      pos.sentry_7_y = CmToMeters(protocol.radar0.opponent_sentry_position_y);
    }
    return pos;
  }

  /**
   * @brief 由 `radar1` 组装 `0x0202 EnemyRobotHP`
   */
  rm::device::EnemyRobotHP BuildEnemyHp(const Protocol &protocol) const {
    rm::device::EnemyRobotHP hp{};
    if constexpr (revision == rm::device::RefereeRevision::k2027V100) {
      hp.heavyengineer_1_HP = protocol.radar1.opponent_heavyengineer_HP;
      hp.reserved_1 = 0;
      hp.standard_3_HP = protocol.radar1.opponent_infantry_3_HP;
      hp.standard_4_HP = protocol.radar1.opponent_infantry_4_HP;
      hp.reserved_2 = 0;
      hp.sentry_7_HP = protocol.radar1.opponent_sentry_HP;
    } else {
      hp.heavyengineer_1_HP = protocol.radar1.opponent_hero_HP;
      hp.reserved_1 = protocol.radar1.opponent_engineer_HP;
      hp.standard_3_HP = protocol.radar1.opponent_infantry_3_HP;
      hp.standard_4_HP = protocol.radar1.opponent_infantry_4_HP;
      hp.reserved_2 = protocol.radar1.reserved;
      hp.sentry_7_HP = protocol.radar1.opponent_sentry_HP;
    }
    return hp;
  }

  RadarCommandSender &radar_command_sender_;  ///< 用于解析阵营与发送方 ID
  RobotInteractionSender interaction_sender_;  ///< `0x0301` 统一发送器
  Protocol latest_info_protocol_{};            ///< 最近一次信息波维护状态
  bool radar0_seen_ = false;                   ///< 是否收到过 `0x0A01`
  bool radar1_seen_ = false;                   ///< 是否收到过 `0x0A02`
  std::optional<TimePoint> last_send_time_;    ///< 最近一次发送时间
};

}  // namespace radar::referee

#endif  // RADAR_INCLUDE_REFEREE_RADAR_TO_SENTRY_SENDER_HPP
