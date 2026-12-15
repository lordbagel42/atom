package actions

import (
	"context"
	"crypto/rand"
	"errors"
	"fmt"
	"strings"
	"time"

	"go.laravel.com/date"
	"go.laravel.com/db"
	"go.laravel.com/model"

	"app/models"
)

const cliLoginLifetime = 10 * time.Minute

// Letters only, without vowels or look-alikes, so a code is easy to compare
// against the terminal or board showing it, and never spells a word.
const readableAlphabet = "BCDFGHJKLMNPQRSTVWXZ"

var (
	ErrCLILoginInvalid = errors.New("sign-in code is invalid or has expired")
	ErrCLILoginPending = errors.New("sign-in has not been approved yet")
)

// StartCLILogin returns the login and the secret only the terminal knows.
func StartCLILogin(ctx context.Context, name string) (models.CLILogin, string, error) {
	now := date.Now(ctx)
	if _, err := model.Query[models.CLILogin]().Where("expires_at", "<=", now).Delete(ctx); err != nil {
		return models.CLILogin{}, "", fmt.Errorf("prune cli logins: %w", err)
	}

	secret, hash, err := generateSecret("cli_")
	if err != nil {
		return models.CLILogin{}, "", err
	}

	code, err := readableCode()
	if err != nil {
		return models.CLILogin{}, "", err
	}

	login := models.CLILogin{Code: code, SecretHash: hash, Name: name, ExpiresAt: now.Add(cliLoginLifetime)}
	if err := model.Create(ctx, &login); err != nil {
		return models.CLILogin{}, "", fmt.Errorf("create cli login: %w", err)
	}

	return login, secret, nil
}

func FindCLILogin(ctx context.Context, code string) (models.CLILogin, error) {
	login, err := model.Query[models.CLILogin]().
		WhereEq("code", strings.ToUpper(strings.TrimSpace(code))).
		WhereNull("user_id").
		Where("expires_at", ">", date.Now(ctx)).
		First(ctx)
	if db.IsNotFound(err) {
		return models.CLILogin{}, ErrCLILoginInvalid
	}

	return login, err
}

// ApproveCLILogin claims the login in one conditional write, so two people
// approving the same code can't both be told the CLI joined their team.
func ApproveCLILogin(ctx context.Context, code string, teamID, userID int64) (models.CLILogin, error) {
	login, err := FindCLILogin(ctx, code)
	if err != nil {
		return models.CLILogin{}, err
	}

	claimed, err := model.Query[models.CLILogin]().
		WhereEq("id", login.ID).
		WhereNull("user_id").
		Update(ctx, db.Values{"team_id": teamID, "user_id": userID})
	if err != nil {
		return models.CLILogin{}, fmt.Errorf("approve cli login: %w", err)
	}
	if claimed == 0 {
		return models.CLILogin{}, ErrCLILoginInvalid
	}

	return login, nil
}

// RedeemCLILogin trades an approved login's secret for an API token once.
// The token reaches as far as the approving member's role does right now.
func RedeemCLILogin(ctx context.Context, secret string) (string, models.Team, error) {
	login, err := model.Query[models.CLILogin]().
		WhereEq("secret_hash", HashToken(secret)).
		Where("expires_at", ">", date.Now(ctx)).
		First(ctx)
	if db.IsNotFound(err) {
		return "", models.Team{}, ErrCLILoginInvalid
	}
	if err != nil {
		return "", models.Team{}, err
	}
	if login.UserID == nil {
		return "", models.Team{}, ErrCLILoginPending
	}

	type redeemed struct {
		plaintext string
		team      models.Team
	}

	result, err := db.TransactionValue(ctx, func(ctx context.Context) (redeemed, error) {
		spent, err := model.Query[models.CLILogin]().WhereEq("id", login.ID).Delete(ctx)
		if err != nil {
			return redeemed{}, fmt.Errorf("spend cli login: %w", err)
		}
		if spent == 0 {
			return redeemed{}, ErrCLILoginInvalid
		}

		plaintext, team, err := createMemberToken(ctx, *login.UserID, *login.TeamID, "CLI on "+login.Name)
		if db.IsNotFound(err) {
			return redeemed{}, ErrCLILoginInvalid
		}

		return redeemed{plaintext, team}, err
	})

	return result.plaintext, result.team, err
}

// createMemberToken issues a token that reaches as far as the member's role
// does right now, revoked with the rest of their grants if they lose it.
func createMemberToken(ctx context.Context, userID, teamID int64, name string) (string, models.Team, error) {
	member, err := FindMembership(ctx, userID, teamID)
	if err != nil {
		return "", models.Team{}, err
	}

	_, plaintext, err := CreateToken(ctx, member.TeamID, name, memberTokenScope(member), nil, &userID)
	if err != nil {
		return "", models.Team{}, err
	}

	return plaintext, *member.Team, nil
}

// memberTokenScope is how far a member's own token reaches: as far as their role.
func memberTokenScope(member models.TeamMember) string {
	if member.CanManageTeam() {
		return models.TokenScopeAdmin
	}

	return models.TokenScopeFleet
}

func readableCode() (string, error) {
	var b [8]byte
	if _, err := rand.Read(b[:]); err != nil {
		return "", fmt.Errorf("generate code: %w", err)
	}

	code := make([]byte, 0, 9)
	for i, v := range b {
		if i == 4 {
			code = append(code, '-')
		}
		code = append(code, readableAlphabet[int(v)%len(readableAlphabet)])
	}

	return string(code), nil
}
