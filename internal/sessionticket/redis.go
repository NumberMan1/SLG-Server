// Package sessionticket 管理登录服和网关共享的一次性登录票据。
package sessionticket

import (
	"context"
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"time"

	"github.com/redis/go-redis/v9"
)

const (
	ticketLifetime = 30 * time.Second
	resumeLifetime = 8 * time.Hour
)

// DefaultPrefix 是登录服和网关共用的默认 Redis 键前缀。
const DefaultPrefix = "slg:login"

var errTicket = errors.New("invalid or expired ticket")

// RedisTickets 在 Redis 中保存尚未消费的登录票据及其账号。
type RedisTickets struct {
	client redis.Cmdable
	prefix string
}

// NewRedisTickets 创建票据存储。同一环境的登录服和网关须使用相同的键前缀。
func NewRedisTickets(client redis.Cmdable, prefix string) *RedisTickets {
	return &RedisTickets{client: client, prefix: prefix + ":"}
}

// Issue 签发短期票据，使用 SET NX 保留可能已存在的同名票据。
func (s *RedisTickets) Issue(ctx context.Context, account string) (string, error) {
	ticket := rand.Text()
	ok, err := s.client.SetNX(ctx, s.key(ticket), account, ticketLifetime).Result()
	if err != nil {
		return "", err
	}
	if !ok {
		return "", errors.New("ticket issuance conflict")
	}
	return ticket, nil
}

// Consume 原子读取并删除票据，同一张票据最多能为一次连接认证获取账号。
func (s *RedisTickets) Consume(ctx context.Context, ticket string) (string, error) {
	if ticket == "" {
		return "", errTicket
	}
	account, err := s.client.GetDel(ctx, s.key(ticket)).Result()
	if errors.Is(err, redis.Nil) {
		return "", errTicket
	}
	return account, err
}

// IssueResume 签发固定期限的重连凭据，凭据可跨网关实例使用。
func (s *RedisTickets) IssueResume(ctx context.Context, account string) (string, error) {
	token := rand.Text()
	ok, err := s.client.SetNX(ctx, s.resumeKey(token), account, resumeLifetime).Result()
	if err != nil {
		return "", err
	}
	if !ok {
		return "", errors.New("resume token issuance conflict")
	}
	return token, nil
}

// Resume 查找重连账号。未找到时返回空账号，连接中断造成的认证回执丢失可用原凭据重试。
func (s *RedisTickets) Resume(ctx context.Context, token string) (string, error) {
	account, err := s.client.Get(ctx, s.resumeKey(token)).Result()
	if errors.Is(err, redis.Nil) {
		return "", nil
	}
	return account, err
}

func (s *RedisTickets) resumeKey(token string) string {
	return s.prefix + "resume:" + tokenDigest(token)
}

// Ready 用独立的短期探针检查签发和消费依赖的 Redis 操作。
func (s *RedisTickets) Ready(ctx context.Context) error {
	// 探针键位于票据摘要之外，即使请求中断，Redis 也会按 TTL 回收它。
	key := s.prefix + "ready:" + rand.Text()
	const value = "ready"
	created, err := s.client.SetNX(ctx, key, value, ticketLifetime).Result()
	if err != nil {
		return err
	}
	if !created {
		return errors.New("ticket readiness probe conflict")
	}
	stored, err := s.client.GetDel(ctx, key).Result()
	if err != nil {
		return err
	}
	if stored != value {
		return errors.New("ticket readiness probe changed")
	}
	return nil
}

func (s *RedisTickets) key(ticket string) string {
	return s.prefix + tokenDigest(ticket)
}

func tokenDigest(token string) string {
	// 键名保存摘要，避免直接暴露能用于认证的凭据。
	sum := sha256.Sum256([]byte(token))
	return hex.EncodeToString(sum[:])
}
