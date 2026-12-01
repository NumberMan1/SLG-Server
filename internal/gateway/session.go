package gateway

import (
	"context"
	"errors"
	"fmt"
	"time"

	"github.com/NumberMan1/orbit/rpc"
	"github.com/NumberMan1/orbit/socket"
	"google.golang.org/protobuf/proto"

	sessionpb "github.com/NumberMan1/slg-server/proto"
)

const (
	protocolVersion      = 1
	sessionKey           = "slg.account"
	maxSessionPayload    = 1024
	maxWorldReplyPayload = 8192
)

type sessionCredentials interface {
	Consume(ctx context.Context, ticket string) (string, error)
	IssueResume(ctx context.Context, account string) (string, error)
	Resume(ctx context.Context, token string) (string, error)
}

// Sessions 为 TCP 和 WebSocket 提供相同的登录票据与重连凭据认证。
type Sessions struct {
	tickets sessionCredentials
}

// NewSessions 使用给定的票据存储创建会话认证处理器。
func NewSessions(tickets sessionCredentials) *Sessions {
	return &Sessions{tickets: tickets}
}

// SessionOptions 配置连接准入、帧大小、发送队列和读写时限。
func SessionOptions() (socket.Options, error) {
	admission, err := socket.NewAdmission(128, 16)
	return socket.Options{
		Admission: admission, MaxPayload: maxWorldReplyPayload, SendQueue: 16,
		ReadTimeout: 15 * time.Second, WriteTimeout: 5 * time.Second,
	}, err
}

// Connect 校验握手帧和凭据，为连接绑定账号并按请求序号返回会话信息。
func (s *Sessions) Connect(ctx context.Context, session *socket.Session, frame rpc.Frame) error {
	if _, authenticated := session.Value(sessionKey); authenticated ||
		frame.ID != uint16(sessionpb.SessionMessageId_SESSION_MESSAGE_ID_CONNECT_REQUEST) || frame.Sequence == 0 ||
		len(frame.Payload) > maxSessionPayload {
		return errors.New("invalid connect frame")
	}
	var request sessionpb.ConnectRequest
	if err := proto.Unmarshal(frame.Payload, &request); err != nil || request.GetProtocolVersion() != protocolVersion {
		return errors.New("invalid connect request")
	}
	ctx, cancel := context.WithTimeout(ctx, 3*time.Second)
	defer cancel()
	reply := &sessionpb.ConnectReply{}
	if token := request.GetResumeToken(); token != "" {
		if request.GetTicket() != "" || request.GetRequestResume() {
			return errors.New("invalid resume request")
		}
		account, err := s.tickets.Resume(ctx, token)
		if err != nil {
			return fmt.Errorf("resume session: %w", err)
		}
		reply.Account, reply.ResumeExpired = account, account == ""
	} else {
		// 登录票据只消费一次，旧客户端保持原有的认证流程。
		account, err := s.tickets.Consume(ctx, request.GetTicket())
		if err != nil {
			return fmt.Errorf("consume ticket: %w", err)
		}
		reply.Account = account
		if request.GetRequestResume() {
			reply.ResumeToken, err = s.tickets.IssueResume(ctx, account)
			if err != nil {
				return fmt.Errorf("issue resume token: %w", err)
			}
		}
	}
	if !reply.ResumeExpired {
		if err := session.SetValue(sessionKey, reply.Account); err != nil {
			return err
		}
		reply.SessionId = session.ID()
	}
	body, err := proto.Marshal(reply)
	if err != nil {
		return err
	}
	return session.Send(rpc.Frame{
		ID: uint16(sessionpb.SessionMessageId_SESSION_MESSAGE_ID_CONNECT_REPLY), Sequence: frame.Sequence, Payload: body,
	})
}
