# User & Auth API

Base URL: `/api/v1/user`
Service: `battle-platform-service`

所有錯誤回應格式：`{"detail": "..."}`。請求欄位／型別驗證失敗（FastAPI/Pydantic）會回 `422`，此時 `detail` 為錯誤陣列。

## 認證方式

需要登入的接口接受以下任一憑證：

- Cookie：`access_token`（登入成功時由伺服器設定，HttpOnly、SameSite=Lax、有效期 24 小時；登出時清除）
- Header：`Authorization: Bearer <access_token>`

Token 為 JWT，有效期 24 小時，payload 含 `sub`（使用者 ID）、`role`、`exp`。

## 資料格式

### UserResponse

```json
{
  "id": 1,
  "user_name": "alice",
  "role": "user",
  "created_at": "2025-01-01T00:00:00Z",
  "updated_at": "2025-01-01T00:00:00Z"
}
```

`role` 可能值：`user`、`operator`、`admin`。

### TokenResponse

```json
{
  "access_token": "<jwt>",
  "token_type": "bearer",
  "user": { "...UserResponse" }
}
```

## 驗證規則

- `user_name` / `new_username`：長度 3–20，僅允許英數字與底線 `^[a-zA-Z0-9_]+$`
- `password` / `new_password`：長度 8–128

## 接口

### POST `/register`

註冊新使用者（角色固定為 `user`），不自動登入。

- Body: `{ "user_name": string, "password": string }`
- 成功 `201`: `UserResponse`
- 錯誤：`409` 使用者名稱已存在；`422` 參數不合法／缺欄位

### POST `/login`

登入並簽發 Token，同時以 `Set-Cookie` 寫入 `access_token`。

- Body: `{ "user_name": string, "password": string }`
- 成功 `200`: `TokenResponse`
- 錯誤：`401` 帳號或密碼錯誤

### POST `/logout`

登出，清除 `access_token` Cookie。無需憑證。

- 成功 `200`: `{ "detail": "已成功登出" }`

### GET `/me`

取得目前登入使用者的個人資料。

- 需登入
- 成功 `200`: `UserResponse`
- 錯誤：`401` 未提供或無效／過期憑證

### PATCH `/me/username`

修改目前使用者的使用者名稱。

- 需登入
- Body: `{ "new_username": string }`
- 成功 `200`: `UserResponse`
- 錯誤：`409` 名稱已被使用（包含與自己原名相同）；`422` 格式不合法；`401` 未登入

### PATCH `/me/password`

修改目前使用者的密碼。

- 需登入
- Body: `{ "old_password": string, "new_password": string }`
- 成功 `200`: `UserResponse`
- 錯誤：`400` 舊密碼錯誤或新舊密碼相同；`422` 新密碼格式不合法；`401` 未登入

### PATCH `/{target_user_id}/promote`

將指定使用者提升為 `operator`。

- 需登入且角色為 `admin`
- Path: `target_user_id` (int)
- 成功 `200`: `UserResponse`
- 錯誤：`400` 對自己操作或目標為 `admin`；`401` 未登入；`403` 非管理員；`404` 目標使用者不存在
