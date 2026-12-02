package testcases

import (
	"strconv"
	"testing"
	"time"

	pb "github.com/NumberMan1/slg-server/proto"
)

func TestSoloTrainingCompletesAndRestarts(t *testing.T) {
	address, _ := startCPPGameServer(t, "127.0.0.1:0")
	world := directWorld(t, address)
	const room, learner, observer, returning = "training", "learner", "observer", "returner"
	if lobby := world(learner, &pb.WorldRequest{ListRooms: true}); len(lobby.GetRooms()) != 2 ||
		lobby.GetRooms()[1].GetId() != room || lobby.GetRooms()[1].GetCapacity() != 1 || lobby.GetSnapshot() != nil {
		t.Fatalf("missing private training entry: %v", lobby)
	}
	join := &pb.WorldRequest{Room: room}
	first, other := world(learner, join), world(observer, join)
	start, isolated := first.GetSnapshot(), other.GetSnapshot()
	offline := world(returning, join).GetSnapshot()
	if start.GetRoom() != room || start.GetYourPlayer() != 1 || start.GetYourSeat() == 0 || start.GetYourAlliance() != 0 ||
		!start.GetMatch().GetBothPlayersPresent() || start.GetTrainingStep() != pb.TrainingStep_TRAINING_STEP_EXPAND ||
		first.GetEconomy().GetRecruitCost() == 0 || start.GetInstance() == isolated.GetInstance() {
		t.Fatalf("invalid isolated training sessions: %v / %v", first, other)
	}
	query := func(account string, initial *pb.WorldSnapshot) *pb.WorldSnapshot {
		t.Helper()
		view := world(account, &pb.WorldRequest{Room: room, KnownInstance: initial.GetInstance()})
		if view.GetResult() != pb.WorldResult_WORLD_RESULT_OK || view.GetSnapshot() == nil {
			t.Fatalf("could not continue private training for %s: %v", account, view)
		}
		return view.GetSnapshot()
	}
	send := func(account string, view *pb.WorldSnapshot, order *pb.MarchOrder) *pb.WorldSnapshot {
		t.Helper()
		reply := world(account, &pb.WorldRequest{Room: room, KnownInstance: view.GetInstance(), Order: order})
		if reply.GetResult() != pb.WorldResult_WORLD_RESULT_OK {
			t.Fatalf("%s order %s failed: %v", account, order.GetCommandId(), reply)
		}
		return reply.GetSnapshot()
	}
	for _, player := range []struct {
		account string
		view    *pb.WorldSnapshot
	}{{learner, start}, {observer, isolated}, {returning, offline}} {
		send(player.account, player.view, &pb.MarchOrder{CommandId: "expand", TargetTileId: tileAt(player.view, -1, 0).GetId(), Troops: 17})
	}
	for deadline := time.Now().Add(8 * time.Second); ; time.Sleep(70 * time.Millisecond) {
		start, isolated = query(learner, start), query(observer, isolated)
		offline = query(returning, offline)
		if start.GetTrainingStep() == pb.TrainingStep_TRAINING_STEP_RECRUIT && isolated.GetTrainingStep() == pb.TrainingStep_TRAINING_STEP_RECRUIT &&
			offline.GetTrainingStep() == pb.TrainingStep_TRAINING_STEP_RECRUIT {
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("capturing land did not advance training: %v / %v", start, isolated)
		}
	}
	if len(start.GetMarches()) != 0 || start.GetMatch().GetHoldEndsAtMs() != 0 {
		t.Fatalf("the script attacked before the player finished preparation: %v", start)
	}
	recruit := &pb.MarchOrder{CommandId: "recruit", TargetTileId: tileAt(start, -2, 0).GetId(), EconomyAction: pb.EconomyAction_ECONOMY_ACTION_RECRUIT}
	start = send(learner, start, recruit)
	if current := query(observer, isolated); current.GetTrainingStep() != pb.TrainingStep_TRAINING_STEP_RECRUIT {
		t.Fatalf("one player's progress leaked to a different session: %v", current)
	}
	isolated = send(observer, isolated, recruit)
	if start.GetTrainingStep() != pb.TrainingStep_TRAINING_STEP_SECURE || start.GetAvailableTroops() != 100 {
		t.Fatalf("recruitment should fill the 17 open slots and unlock the objective: %v", start)
	}
	offline = send(returning, offline, recruit)
	send(returning, offline, &pb.MarchOrder{CommandId: "capture", TargetTileId: offline.GetMatch().GetObjectiveTileId(), Troops: 20})
	// 让对手先派兵抢中立白石渡，玩家的部队仍可抢先抵达并防守。
	flank := tileAt(start, 1, 0).GetId()
	for deadline := time.Now().Add(7 * time.Second); ; time.Sleep(50 * time.Millisecond) {
		view := world(learner, &pb.WorldRequest{Room: room, KnownInstance: start.GetInstance()})
		marches := view.GetSnapshot().GetMarches()
		if len(marches) == 1 && marches[0].GetPlayer() == 2 && marches[0].GetTargetTileId() == flank &&
			marches[0].GetArrivesAtMs()-view.GetServerTimeMs() <= 1500 {
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("the opponent did not advance along its flank: %v", view)
		}
	}
	send(learner, start, &pb.MarchOrder{CommandId: "capture", TargetTileId: start.GetMatch().GetObjectiveTileId(), Troops: 60,
		ContinuousBattle: true, TroopType: pb.TroopType_TROOP_TYPE_BOW})
	// 只轮询主训练局。另两局下次访问时，应当补算对手的完整行动。
	for deadline := time.Now().Add(36 * time.Second); ; time.Sleep(90 * time.Millisecond) {
		start = query(learner, start)
		if start.GetMatch().GetWinner() != 0 {
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("training did not finish: %v", start.GetMatch())
		}
	}
	isolated = query(observer, isolated)
	recovered := directWorld(t, address)(returning, &pb.WorldRequest{Room: room, KnownInstance: offline.GetInstance()}).GetSnapshot()
	if recovered.GetYourSeat() != offline.GetYourSeat() || tileAt(recovered, 1, 0).GetOwner() != 2 ||
		(recovered.GetLastBattle().GetAttacker() != 2 && len(recovered.GetBattles()) == 0) {
		t.Fatalf("reconnecting after a march skipped the scheduled opponent: %v", recovered)
	}
	if battle := start.GetLastBattle(); start.GetMatch().GetWinner() != 1 || battle.GetAttacker() != 2 ||
		battle.GetAttackerTroops() != 40 || isolated.GetMatch().GetWinner() != 2 {
		t.Fatalf("training did not resolve victory after one defense or defeat against the opponent: %v / %v", start, isolated)
	}
	next := world(learner, &pb.WorldRequest{Room: room, KnownInstance: start.GetInstance(), Rematch: true}).GetSnapshot()
	if next.GetInstance() == start.GetInstance() || next.GetTrainingStep() != pb.TrainingStep_TRAINING_STEP_EXPAND ||
		next.GetMatch().GetNumber() != 2 || next.GetMatch().GetWinner() != 0 || tileAt(next, -1, 0).GetOwner() != 0 {
		t.Fatalf("solo rematch did not reset the lesson: %v", next)
	}
	reconnected := directWorld(t, address)
	if view := reconnected(learner, &pb.WorldRequest{Room: room, KnownInstance: start.GetInstance()}).GetSnapshot(); view.GetInstance() != next.GetInstance() {
		t.Fatalf("reconnecting with the previous round could not resume the same training: %v", view)
	}
	send(learner, next, &pb.MarchOrder{CommandId: "expand", TargetTileId: tileAt(next, -1, 0).GetId(), Troops: 20})
	if view := reconnected(learner, &pb.WorldRequest{Room: room, KnownInstance: next.GetInstance()}).GetSnapshot(); view.GetYourSeat() != next.GetYourSeat() {
		t.Fatalf("reconnecting did not retain the lesson: %v", view)
	}
	if reply := world(learner, &pb.WorldRequest{Room: room, KnownInstance: next.GetInstance(), LeaveSeat: next.GetYourSeat()}); !reply.GetLeftRoom() {
		t.Fatalf("could not exit while a training march was active: %v", reply)
	}
	if stale := reconnected(learner, &pb.WorldRequest{Room: room, KnownInstance: next.GetInstance()}); stale.GetResult() != pb.WorldResult_WORLD_RESULT_SEAT_LOST {
		t.Fatalf("a stale read restarted an exited lesson: %v", stale)
	}
	reopened := world(learner, join).GetSnapshot()
	if reopened.GetMatch().GetNumber() != 1 || reopened.GetInstance() == next.GetInstance() {
		t.Fatalf("explicit entry did not start a new lesson: %v", reopened)
	}
	if stale := reconnected(learner, &pb.WorldRequest{Room: room, KnownInstance: next.GetInstance()}); stale.GetResult() != pb.WorldResult_WORLD_RESULT_SEAT_LOST || stale.GetSnapshot() != nil {
		t.Fatalf("a stale read attached to the new training: %v", stale)
	}
	initial := first.GetSnapshot()
	if stale := reconnected(learner, &pb.WorldRequest{Room: room, KnownInstance: initial.GetInstance(), LeaveSeat: initial.GetYourSeat()}); stale.GetResult() != pb.WorldResult_WORLD_RESULT_SEAT_LOST || stale.GetLeftRoom() {
		t.Fatalf("a stale leave closed the newly opened training: %v", stale)
	}
	if current := query(learner, reopened); current.GetInstance() != reopened.GetInstance() {
		t.Fatalf("stale requests changed the new training: %v", current)
	}
	if frontier := world(learner, &pb.WorldRequest{}).GetSnapshot(); frontier.GetTrainingStep() != pb.TrainingStep_TRAINING_STEP_UNSPECIFIED ||
		frontier.GetYourSeat() == 0 || frontier.GetMatch().GetBothPlayersPresent() {
		t.Fatalf("training used a shared multiplayer seat: %v", frontier)
	}
}

func TestSoloTrainingCapacityInLobby(t *testing.T) {
	address, _ := startCPPGameServer(t, "127.0.0.1:0")
	world := directWorld(t, address)
	join := &pb.WorldRequest{Room: "training"}
	var first *pb.WorldSnapshot
	for i := range 256 {
		view := world("solo"+strconv.Itoa(i), join).GetSnapshot()
		if view.GetYourSeat() == 0 {
			t.Fatalf("training slot %d could not be opened", i)
		}
		if i == 0 {
			first = view
		}
	}
	entry := func(account string) *pb.WorldRoom {
		t.Helper()
		for _, room := range world(account, &pb.WorldRequest{ListRooms: true}).GetRooms() {
			if room.GetId() == "training" {
				return room
			}
		}
		t.Fatal("training missing from lobby")
		return nil
	}
	if !entry("new").GetUnavailable() || entry("solo0").GetUnavailable() {
		t.Fatal("lobby did not distinguish a full pool from a resumable training")
	}
	if reply := world("new", join); reply.GetResult() != pb.WorldResult_WORLD_RESULT_FULL {
		t.Fatalf("a full training pool accepted an extra player: %v", reply)
	}
	if resumed := world("solo0", join).GetSnapshot(); resumed.GetInstance() != first.GetInstance() {
		t.Fatalf("a full pool did not retain an existing private training: %v", resumed)
	}
	if reply := world("solo0", &pb.WorldRequest{Room: "training", KnownInstance: first.GetInstance(), LeaveSeat: first.GetYourSeat()}); !reply.GetLeftRoom() {
		t.Fatalf("could not free a training slot: %v", reply)
	}
	if entry("new").GetUnavailable() || world("new", join).GetSnapshot().GetYourSeat() == 0 {
		t.Fatal("a freed slot did not reopen training")
	}
}
