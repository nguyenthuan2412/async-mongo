# Java benchmark image (official mongodb-driver-sync). Build context: bench/java.
FROM maven:3.9-eclipse-temurin-25 AS build
WORKDIR /b
COPY pom.xml .
RUN mvn -q dependency:go-offline
COPY src src
RUN mvn -q package -DskipTests

FROM eclipse-temurin:25-jre
WORKDIR /b
COPY --from=build /b/target/bench-java-1.jar .
COPY --from=build /b/target/lib ./lib
ENTRYPOINT ["java"]
