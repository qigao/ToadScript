# Toad 文档索引

## 核心文档

- [语言指南](./language-guide.md)
- [语法参考](./grammar.md)
- [API 参考](./api/api-reference.md)
- [架构说明](./ARCHITECTURE.md)
- [开发者架构](./advanced/architecture.md)
- [模块说明](./modules/README.md)

## 结构化文档映射

Toad 使用 `mapper` 进行 class-first JSON/YAML/XML 映射。class 字段
声明是唯一类型来源：

```toad
import("mapper");

class User {
    name: string;
    age: int64;
}

var user = mapper.read_json(User, "{\"name\":\"Ada\",\"age\":37}");
var json = mapper.write_json(user);
```

详见 [Mapper 模块](../modules/mapper/README.md)。文档解析由 Salts
Salts DataBind parser APIs 提供；Toad 不再提供独立 schema、codec 或二进制
DataBind 公共接口。

## 其他模块

- `parser`: 配置文本解析
- `os`: 进程、服务、日志和系统电源操作
- `timer`: 一次性定时与固定延迟调度
- `ta` / `fin` / `strategy`: 时间序列、金融与策略辅助
- `vec`: 向量操作
- `net` / `http`: 网络与 HTTP 能力
- `db`: TurboDB::Orm 数据库能力；driver/module 由用户显式配置

## 构建与测试

```powershell
slate build --preset release
slate test --preset tests
```

依赖恢复和 MSVC preset 见[仓库构建说明](../README.md#build-and-test)。
