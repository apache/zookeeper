# Apache ZooKeeper 中文说明 [![GitHub Actions CI][ciBadge]][ciLink] [![Travis CI][trBadge]][trLink] [![Maven Central][mcBadge]][mcLink] [![License][liBadge]][liLink]

<p align="left">
  <a href="https://zookeeper.apache.org/">
    <img src="https://zookeeper.apache.org/images/zookeeper_small.gif"" alt="https://zookeeper.apache.org/"><br/>
  </a>
</p>

有关 Apache ZooKeeper 的最新信息，请访问我们的官方网站：

   https://zookeeper.apache.org

以及我们的 Wiki：

   https://cwiki.apache.org/confluence/display/ZOOKEEPER

## 打包 / 发布产物

可以从 https://zookeeper.apache.org/releases.html 下载，
或在使用 Maven 构建项目后在 zookeeper-assembly/target 目录中找到。

    apache-zookeeper-[version].tar.gz

        包含全部源代码文件，可通过以下命令构建：
        mvn clean install

        如需为 zookeeper-server 和 zookeeper-jute 生成聚合的 API 文档（apidocs）：
        mvn javadoc:aggregate
        （生成的文件位于 target/site/apidocs）

    apache-zookeeper-[version]-bin.tar.gz

        包含运行 ZooKeeper 所需的全部 jar 文件
        完整文档也可在 docs 目录中找到

自 3.5.5 版本起，父工程（parent）、zookeeper 和 zookeeper-jute 构件
会在版本发布经 Apache ZooKeeper PMC 投票批准后，部署到中央仓库：

  https://repo1.maven.org/maven2/org/apache/zookeeper/zookeeper

## Java 8

如果打算使用 Java 1.8 编译，请使用较新的版本，
建议 u211 或以上。

# 参与贡献

我们随时欢迎新的贡献者加入项目！请参阅 [如何参与贡献（How to Contribute）](https://cwiki.apache.org/confluence/display/ZOOKEEPER/HowToContribute)，了解如何通过 Pull Request 提交补丁以及我们的贡献工作流程。


[ciBadge]: https://github.com/apache/zookeeper/workflows/CI/badge.svg
[ciLink]: https://github.com/apache/zookeeper/actions
[liBadge]: https://img.shields.io/github/license/apache/zookeeper?color=282661
[liLink]: https://github.com/apache/zookeeper/blob/master/LICENSE.txt
[mcBadge]: https://img.shields.io/maven-central/v/org/apache/zookeeper/zookeeper
[mcLink]: https://zookeeper.apache.org/releases
[trBadge]: https://travis-ci.org/apache/zookeeper.svg?branch=master
[trLink]: https://travis-ci.org/apache/zookeeper
